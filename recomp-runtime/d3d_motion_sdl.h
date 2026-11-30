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

/* A full-screen pass; blend lays it over the target by its alpha and keeps
   the target's alpha (the debug view). */
SDL_GPUGraphicsPipeline *createMotionPipeline(RecompD3dPresenter *presenter, const std::string &source,
    SDL_GPUTextureFormat format, bool blend, SDL_GPUSampleCount samples)
{
    SDL_GPUShader *vertex = createShader(presenter, source, true, {}, 0u, 0u);
    SDL_GPUShader *fragment = vertex != nullptr ? createShader(presenter, source, false, {}, 1u, 1u) : nullptr;
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    if (fragment != nullptr) {
        SDL_GPUColorTargetDescription color{};
        color.format = format;
        if (blend) {
            color.blend_state.enable_blend = true;
            color.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
            color.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
            color.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
            color.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
            color.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            color.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        }
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vertex;
        info.fragment_shader = fragment;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.multisample_state.sample_count = samples;  // the debug view draws into the main target
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1u;
        pipeline = SDL_CreateGPUGraphicsPipeline(presenter->device, &info);
    }
    if (vertex != nullptr) SDL_ReleaseGPUShader(presenter->device, vertex);
    if (fragment != nullptr) SDL_ReleaseGPUShader(presenter->device, fragment);
    return pipeline;
}

// The reprojection and debug passes and the vector target, for the current main size and samples.
bool ensureMotion(RecompD3dPresenter *presenter)
{
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    if (presenter->motion_pipeline != nullptr && presenter->motion_width == width &&
        presenter->motion_height == height && presenter->motion_samples == presenter->msaa) return true;
    releaseMotion(presenter);
    static const char vertex_hlsl[] =
        "float4 vs_main(uint id : SV_VertexID) : SV_Position {\n"
        " float2 p = float2((id << 1) & 2, id & 2);\n"
        " return float4(p * float2(2,-2) + float2(-1,1), 0, 1); }\n";
    const std::string motion = std::string(
        "[[vk::binding(0, 2)]] Texture2D<float4> motion_depth_texture : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState motion_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Motion : register(b0) { " RECOMP_MOTION_FIELDS " };\n"
        "float recompMotionDepthAt(int2 p) { return motion_depth_texture.Load(int3(p, 0)).x; }\n") +
        vertex_hlsl + RECOMP_MOTION_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return float4(recompMotion(p), 0, 0); }\n";
    const std::string debug = std::string(
        "[[vk::binding(0, 2)]] Texture2D<float4> motion_value : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState motion_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Motion : register(b0) { " RECOMP_MOTION_FIELDS " };\n"
        "float2 recompMotionAt(int2 p) { return motion_value.Load(int3(p, 0)).xy; }\n") +
        vertex_hlsl + RECOMP_MOTION_DEBUG_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return recompMotionDebug(p); }\n";
    presenter->motion_pipeline = createMotionPipeline(presenter, motion,
        SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, false, SDL_GPU_SAMPLECOUNT_1);
    presenter->motion_debug_pipeline = createMotionPipeline(presenter, debug,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, true, presenter->msaa);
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
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) return false;
    // Ambient occlusion may have resolved the copy already; resolving it again is cheap and keeps this simple.
    if (copy) resolveTarget(presenter, presenter->ao_copy, presenter->ao_copy_resolved);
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
        presenter->main_resolved = false;
    }
    return true;
}

/* A frame with no scene draw has no motion: zero what the last scene frame left. */
void clearMotion(RecompD3dPresenter *presenter)
{
    if (presenter->motion_texture == nullptr) return;
    flushSegment(presenter);
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) return;
    SDL_GPUColorTargetInfo target{};
    target.texture = presenter->motion_texture;
    target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) SDL_EndGPURenderPass(pass);
}

/* A 3D draw into the main target and its depth, outside a visibility test:
   the scene, including its blended effects, which an upscaler resolves too. */
bool motionJitters(const RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    return presenter->motion.jitter && !presenter->visibility_open && !draw.target.offscreen &&
        !draw.target.no_depth && !draw.target.custom_depth && !layout.pretransformed &&
        (draw.has_transform || draw.program_count != 0u) && draw.depth.depth_test_enable;
}

void motionDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    if (!presenter->motion.vectors) return;
    if (aoSceneDraw(draw, layout)) {
        presenter->motion_scene = true;
        if (!draw.has_transform || draw.program_count != 0u) return;
        /* The camera's viewport in host pixels of the main target, which may
           not be bound yet, so its scale comes from its size. */
        const float width = static_cast<float>(mainWidth(presenter));
        const float height = static_cast<float>(mainHeight(presenter));
        float viewport[6] = {0.0f, 0.0f, width, height, 0.0f, 1.0f};
        if (draw.viewport[2] > 0.0f) {
            const float scale_x = width / presenter->config.width, scale_y = height / presenter->config.height;
            viewport[0] = draw.viewport[0] * scale_x;
            viewport[1] = draw.viewport[1] * scale_y;
            viewport[2] = draw.viewport[2] * scale_x;
            viewport[3] = draw.viewport[3] * scale_y;
            viewport[4] = draw.viewport[4];
            viewport[5] = draw.viewport[5];
        }
        recomp_motion_offer_camera(presenter->motion_camera, draw.view_projection, viewport,
            presenter->motion_jitter, draw.index_count != 0u ? draw.index_count : draw.vertex_count);
    } else if (presenter->motion_scene && !presenter->motion_done && !draw.target.offscreen &&
        layout.pretransformed) {
        runMotion(presenter);
    }
}

#endif
