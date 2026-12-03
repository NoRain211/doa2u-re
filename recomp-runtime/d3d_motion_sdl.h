// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's motion vector passes, included inside its anonymous
   namespace after ambient occlusion's (d3d_motion.h has the HLSL). They match
   the Direct3D 11 presenter's. The depth input must be single-sampled: the
   main depth at 1x, and with MSAA ambient occlusion's resolved depth copy,
   which the scene draws also write while motion vectors are on. */
#ifndef DOA2U_RECOMP_D3D_MOTION_SDL_H
#define DOA2U_RECOMP_D3D_MOTION_SDL_H

void releaseMotion(RecompD3dPresenter *presenter)
{
    for (SDL_GPUGraphicsPipeline *pipeline : {presenter->motion_pipeline, presenter->motion_debug_pipeline}) {
        if (pipeline != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, pipeline);
    }
    presenter->motion_pipeline = presenter->motion_debug_pipeline = nullptr;
    if (presenter->motion_texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->motion_texture);
    presenter->motion_texture = nullptr;
    presenter->motion_width = presenter->motion_height = 0u;
    presenter->motion_samples = SDL_GPU_SAMPLECOUNT_1;
}

// The reprojection and debug passes and the vector target, for the current main size and samples.
bool ensureMotion(RecompD3dPresenter *presenter)
{
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    if (presenter->motion_pipeline != nullptr && presenter->motion_width == width &&
        presenter->motion_height == height && presenter->motion_samples == presenter->msaa) return true;
    releaseMotion(presenter);
    const std::string motion = std::string(
        "[[vk::binding(0, 2)]] Texture2D<float4> motion_depth_texture : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState motion_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Motion : register(b0) { " RECOMP_MOTION_FIELDS " };\n"
        "float recompMotionDepthAt(int2 p) { return motion_depth_texture.Load(int3(p, 0)).x; }\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS RECOMP_MOTION_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return float4(recompMotion(p), 0, 0); }\n");
    const std::string debug = std::string(
        "[[vk::binding(0, 2)]] Texture2D<float4> motion_value : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState motion_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Motion : register(b0) { " RECOMP_MOTION_FIELDS " };\n"
        "float2 recompMotionAt(int2 p) { return motion_value.Load(int3(p, 0)).xy; }\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS RECOMP_MOTION_DEBUG_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return recompMotionDebug(p); }\n");
    SDL_GPUColorTargetBlendState debug_blend{};
    debug_blend.enable_blend = true;
    debug_blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    debug_blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    debug_blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
    debug_blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    debug_blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    debug_blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    presenter->motion_pipeline = createFullscreenPipeline(presenter, motion, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
    presenter->motion_debug_pipeline = createFullscreenPipeline(presenter, debug, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, &debug_blend, presenter->msaa);
    if (presenter->motion_pipeline != nullptr && presenter->motion_debug_pipeline != nullptr) {
        presenter->motion_texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, width, height);
    }
    if (presenter->motion_texture == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors unavailable: %s\n", SDL_GetError());
        releaseMotion(presenter);
        return false;
    }
    presenter->motion_width = width;
    presenter->motion_height = height;
    presenter->motion_samples = presenter->msaa;
    return true;
}

/* Writes this frame's vectors from the main depth, then with the debug view
   blends them over the scene. Without a readable depth or the passes, motion
   vectors and jitter turn off for the run. */
bool runMotion(RecompD3dPresenter *presenter)
{
    presenter->motion_done = true;
    const bool copy = presenter->msaa_count > 1u;
    if ((copy && (presenter->ao_copy == nullptr || presenter->ao_copy_failed)) || !ensureMotion(presenter)) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors cannot read this depth buffer;"
            " they and the jitter stay off\n");
        presenter->motion = {};
        presenter->motion_jitter[0] = presenter->motion_jitter[1] = 0.0f;
        return false;
    }
    flushSegment(presenter);
    if (!presenter->ao || presenter->ao_done) presenter->segment.depth_copy = nullptr;
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) return false;
    if (copy) resolveDepthCopy(presenter);
    else flushPendingClearFor(presenter, presenter->main_depth);
    const RecompMotionConstants constants =
        recomp_motion_constants(presenter->motion_camera, presenter->motion_previous);
    const SDL_GPUTextureSamplerBinding depth = {copy ? presenter->ao_copy_resolved : presenter->main_depth,
        presenter->point_sampler};
    SDL_GPUColorTargetInfo target{};
    target.texture = presenter->motion_texture;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->motion_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &depth, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    if (presenter->motion.debug) {
        const SDL_GPUTextureSamplerBinding vectors = {presenter->motion_texture, presenter->point_sampler};
        target.texture = presenter->main_color;
        target.load_op = SDL_GPU_LOADOP_LOAD;
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
            SDL_BindGPUGraphicsPipeline(pass, presenter->motion_debug_pipeline);
            SDL_BindGPUFragmentSamplers(pass, 0u, &vectors, 1u);
            SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
            SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
            SDL_EndGPURenderPass(pass);
        }
        markMainWritten(presenter);
    }
    return true;
}

/* A frame with no scene draw has no motion: zero what the last scene frame left. */
void clearMotion(RecompD3dPresenter *presenter)
{
    if (presenter->motion_texture == nullptr) return;
    flushSegment(presenter);
    const SDL_FColor zero{};
    clearTexture(presenter, presenter->motion_texture, &zero, nullptr, nullptr, nullptr);
}

bool motionJitters(const RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    return recompD3dMotionJitters(presenter->motion.jitter, presenter->visibility_open, draw, layout);
}

void motionDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    recompD3dMotionDrawBoundary(presenter->motion.vectors, presenter->motion_scene, presenter->motion_done,
        presenter->motion_camera, presenter->motion_jitter, mainWidth(presenter), mainHeight(presenter),
        presenter->config.width, presenter->config.height, draw, layout, [&] { runMotion(presenter); });
}

#endif
