// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's ambient occlusion passes, included inside its
   anonymous namespace after the helpers they reuse (d3d_ao.h has the HLSL). */
#ifndef DOA2U_RECOMP_D3D_AO_SDL_H
#define DOA2U_RECOMP_D3D_AO_SDL_H

/* Ambient occlusion (d3d_ao.h) matches the D3D11 presenter's three passes. Its
   depth input must be a single-sample texture: the main depth at 1x, and with
   MSAA the occlusion-sized depth the scene draws were replayed into
   (aoReplayDepth) or, with motion vectors or RECOMP_D3D_AO_DEPTH_REPLAY=0,
   the resolved depth copy they wrote (aoDepthCopy). */
void releaseAo(RecompD3dPresenter *presenter)
{
    for (SDL_GPUGraphicsPipeline *pipeline : {presenter->ao_linear_z_pipeline, presenter->ao_occlusion_pipeline,
            presenter->ao_blur_pipeline, presenter->ao_apply_pipeline}) {
        if (pipeline != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, pipeline);
    }
    presenter->ao_linear_z_pipeline = presenter->ao_occlusion_pipeline = presenter->ao_blur_pipeline =
        presenter->ao_apply_pipeline = nullptr;
    for (SDL_GPUTexture *texture : presenter->ao_texture) {
        if (texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, texture);
    }
    presenter->ao_texture[0] = presenter->ao_texture[1] = nullptr;
    if (presenter->ao_linear_z_texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->ao_linear_z_texture);
    presenter->ao_linear_z_texture = nullptr;
    presenter->ao_width = presenter->ao_height = 0u;
    presenter->ao_samples = SDL_GPU_SAMPLECOUNT_1;
    presenter->ao_depth_reversed = false;
}

void releaseAoCopy(RecompD3dPresenter *presenter)
{
    ++presenter->resource_generation;  // ResolvedDraw names the depth copy and its shaders
    for (SDL_GPUTexture *texture : {presenter->ao_copy, presenter->ao_copy_resolved}) {
        dropPendingClearFor(presenter, texture);
        if (texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, texture);
    }
    presenter->ao_copy = presenter->ao_copy_resolved = nullptr;
    presenter->ao_copy_format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    presenter->ao_copy_reversed = false;
    presenter->ao_copy_failed = false;
    presenter->depth_copy_state = DepthCopyState::Discarded;
    presenter->segment.depth_copy = nullptr;
}

void releaseAoReplay(RecompD3dPresenter *presenter)
{
    ++presenter->resource_generation;  // ResolvedDraw names the replay depth and its pipeline
    dropPendingClearFor(presenter, presenter->ao_replay_depth);
    if (presenter->ao_replay_depth != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->ao_replay_depth);
    presenter->ao_replay_depth = nullptr;
    presenter->ao_replay_failed = presenter->ao_replay_started = false;
    presenter->segment.replay_depth = nullptr;
}

/* Both depths occlusion can read with MSAA, and their failures. */
void releaseAoDepthSinks(RecompD3dPresenter *presenter)
{
    releaseAoCopy(presenter);
    releaseAoReplay(presenter);
}

/* Whether occlusion with MSAA replays the scene's depth (aoReplayDepth) rather
   than copying it; motion vectors need the full-size copy. */
bool aoDepthReplay(const RecompD3dPresenter *presenter)
{
    return presenter->ao_depth_replay && presenter->msaa_count > 1u && !presenter->motion.vectors;
}

/* Where draws into the main target and its depth also put their depth for
   occlusion and motion vectors with MSAA: SDL_GPU can neither sample nor
   resolve a multisampled depth target. None at 1x, for other targets, once
   the frame's passes are done, or after the sink failed. */
AoDepthSink aoDepthSink(const RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth)
{
    if (presenter->msaa_count <= 1u || color != presenter->main_color || depth == nullptr ||
        depth != presenter->main_depth) return AoDepthSink::None;
    const bool need_ao = presenter->ao && !presenter->ao_done;
    if (aoDepthReplay(presenter))
        return need_ao && !presenter->ao_replay_failed ? AoDepthSink::Replay : AoDepthSink::None;
    const bool need_motion = presenter->motion.vectors && !presenter->motion_done;
    return (need_ao || need_motion) && !presenter->ao_copy_failed ? AoDepthSink::Copy : AoDepthSink::None;
}

/* AoDepthSink::Copy: the draws write their depth to this second color target
   too, which runAo/runMotion resolve. Null when the device cannot make it. */
SDL_GPUTexture *aoDepthCopy(RecompD3dPresenter *presenter)
{
    if (presenter->ao_copy != nullptr) {
        if (presenter->depth_copy_state == DepthCopyState::Discarded) {
            const float v = presenter->ao_copy_reversed ? (1.0f - presenter->last_depth_clear) : presenter->last_depth_clear;
            const SDL_FColor clear = {v, v, v, v};
            queueColorClear(presenter, presenter->ao_copy, clear);
            presenter->depth_copy_state = DepthCopyState::Dirty;
        }
        return presenter->ao_copy;
    }
    /* When only AO needs the MSAA depth copy (no motion vectors), store
       1 - z in R16_FLOAT: reversed float keeps ~0.1% relative depth precision
       all the way to the far plane while halving 4K 8x MSAA VRAM & ROP traffic. */
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    bool reversed = false;
    const auto formatSupported = [presenter](SDL_GPUTextureFormat fmt) {
        return SDL_GPUTextureSupportsSampleCount(presenter->device, fmt, presenter->msaa) &&
            SDL_GPUTextureSupportsFormat(presenter->device, fmt, SDL_GPU_TEXTURETYPE_2D,
                SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    };
    if (!presenter->motion.vectors && formatSupported(SDL_GPU_TEXTUREFORMAT_R16_FLOAT)) {
        format = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
        reversed = true;
    }
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    if (formatSupported(format)) {
        presenter->ao_copy = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, format,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, width, height, 1u, 1u, presenter->msaa);
        presenter->ao_copy_resolved = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, format,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, width, height);
    }
    if (presenter->ao_copy == nullptr || presenter->ao_copy_resolved == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: ambient occlusion has no depth-copy target at MSAA %u;"
            " it stays off\n", presenter->msaa_count);
        releaseAoCopy(presenter);
        presenter->ao_copy_failed = true;
        return nullptr;
    }
    presenter->ao_copy_format = format;
    presenter->ao_copy_reversed = reversed;
    // Match the active main depth clear value until the scene draws.
    const float v = reversed ? (1.0f - presenter->last_depth_clear) : presenter->last_depth_clear;
    const SDL_FColor clear = {v, v, v, v};
    queueColorClear(presenter, presenter->ao_copy, clear);
    presenter->depth_copy_state = DepthCopyState::Dirty;
    return presenter->ao_copy;
}

/* AoDepthSink::Replay: after each segment, the draws that write depth are
   drawn again into this single-sample depth at the occlusion size, with a
   shader that keeps only their discards and no color target (flushSegment).
   That costs a fraction of writing and resolving a main-size multisampled
   copy, and occlusion samples it directly. Null when the device cannot make it. */
SDL_GPUTexture *aoReplayDepth(RecompD3dPresenter *presenter)
{
    if (presenter->ao_replay_depth == nullptr) {
        uint32_t width = 0u, height = 0u;
        recomp_ao_target_size(mainWidth(presenter), mainHeight(presenter), width, height);
        for (const SDL_GPUTextureFormat format : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_D24_UNORM,
                SDL_GPU_TEXTUREFORMAT_D16_UNORM}) {
            if (!SDL_GPUTextureSupportsFormat(presenter->device, format, SDL_GPU_TEXTURETYPE_2D,
                    SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)) continue;
            presenter->ao_replay_depth = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, format,
                SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, width, height);
            presenter->ao_replay_format = format;
            break;
        }
        if (presenter->ao_replay_depth == nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: ambient occlusion has no replay depth at MSAA %u;"
                " it stays off\n", presenter->msaa_count);
            presenter->ao_replay_failed = true;
            return nullptr;
        }
    }
    // Match the active main depth clear value until the scene draws.
    if (!presenter->ao_replay_started) {
        queueDepthClear(presenter, presenter->ao_replay_depth, true, presenter->last_depth_clear, false, 0u);
        presenter->ao_replay_started = true;
    }
    return presenter->ao_replay_depth;
}

/* Resolves the MSAA depth copy once per scene/draw batch; discards the MSAA
   source once neither AO nor motion vectors still need it this frame. */
void resolveDepthCopy(RecompD3dPresenter *presenter)
{
    if (presenter->depth_copy_state != DepthCopyState::Dirty) return;
    const bool discard = (!presenter->ao || presenter->ao_done) &&
        (!presenter->motion.vectors || presenter->motion_done);
    resolveTarget(presenter, presenter->ao_copy, presenter->ao_copy_resolved, discard);
    presenter->depth_copy_state = discard ? DepthCopyState::Discarded : DepthCopyState::Resolved;
}

/* A draw whose depth-copy or depth-only replay shader failed draws on without
   it, and that sink is freed; it stays off until a quality change. */
void dropAoDepthSink(RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth, AoDepthSink sink)
{
    bool &failed = sink == AoDepthSink::Copy ? presenter->ao_copy_failed : presenter->ao_replay_failed;
    failed = true;
    useTarget(presenter, color, depth);  // flushes the draws that wrote the sink
    if (sink == AoDepthSink::Copy) releaseAoCopy(presenter);
    else releaseAoReplay(presenter);
    failed = true;
}

/* A live quality change (scale, MSAA, or depth copy): restart draw-shader
   precompilation off the render thread for the active settings, as at creation. */
void aoPrecompile(RecompD3dPresenter *presenter)
{
    presenter->precompile_stop = true;
    if (presenter->precompile.joinable()) presenter->precompile.join();
    presenter->precompile_stop = false;
    try {
        presenter->precompile = std::thread(precompileDrawShaders, presenter,
            presenter->scale != 1.0f && !presenter->native_depth_bias,
            presenter->msaa_count, (presenter->ao || presenter->motion.vectors) && presenter->msaa_count > 1u);
    } catch (const std::system_error &) {
        // They then compile on first use.
    }
}

/* The draw shader's color as usual and, in a second target, the depth it writes.
   When reversed is true (R16_FLOAT depth copy), stores 1 - z for float precision. */
bool aoDepthCopySource(std::string &hlsl, bool reversed)
{
    // A scaled depth bias already writes SV_Depth; the copy takes the same value.
    static const std::string biased = "struct DepthOutput { float4 color : SV_TARGET; float depth : SV_Depth; };";
    const size_t at = hlsl.find(biased);
    if (at != std::string::npos) {
        hlsl.replace(at, biased.size(),
            "struct DepthOutput { float4 color : SV_TARGET0; float copy : SV_TARGET1; float depth : SV_Depth; };");
        const size_t result = hlsl.rfind("    output.color = ps_color(input); return output;");
        if (result == std::string::npos) return false;
        hlsl.insert(result, reversed ? "    output.copy = 1.0f - output.depth;\n" : "    output.copy = output.depth;\n");
    } else {
        const size_t entry = hlsl.find("float4 ps_main(");
        if (entry == std::string::npos) return false;
        hlsl.replace(entry, 15u, "float4 ps_color(");
        hlsl += "\nstruct DepthCopyOutput { float4 color : SV_TARGET0; float copy : SV_TARGET1; };\n"
            "DepthCopyOutput ps_main(VSOut input) {\n"
            "    DepthCopyOutput output;\n"
            "    output.color = ps_color(input);\n"
            "    output.copy = ";
        hlsl += reversed ? "1.0f - input.position.z;\n" : "input.position.z;\n";
        hlsl += "    return output;\n}\n";
    }
    return true;
}

bool ensureAo(RecompD3dPresenter *presenter)
{
    uint32_t width = 0u, height = 0u;
    recomp_ao_target_size(mainWidth(presenter), mainHeight(presenter), width, height);
    const bool reversed = presenter->msaa_count > 1u && presenter->ao_copy_reversed;
    if (presenter->ao_occlusion_pipeline != nullptr && presenter->ao_width == width &&
        presenter->ao_height == height && presenter->ao_samples == presenter->msaa &&
        presenter->ao_depth_reversed == reversed) return true;
    releaseAo(presenter);
    const std::string header =
        "[[vk::binding(0, 2)]] Texture2D<float4> ao_depth : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState ao_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS;
    /* Linear view depth at half resolution, then occlusion over that texture. */
    const std::string linear_z = header + RECOMP_AO_DEPTH_HLSL RECOMP_AO_LINEAR_Z_HLSL
        "float ps_main(float4 p : SV_Position) : SV_Target { return recompAoLinearZ(p); }\n";
    const std::string occlusion =
        "[[vk::binding(0, 2)]] Texture2D<float4> ao_linear_z : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState ao_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS
        "float recompAoLinearZAt(int2 p) { return ao_linear_z.Load(int3(p, 0)).x; }\n"
        RECOMP_AO_KERNEL_HLSL RECOMP_AO_HALF_OCCLUSION_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return recompAoHalfOcclusion(p); }\n";
    const std::string blur =
        "[[vk::binding(0, 2)]] Texture2D<float4> ao_value : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState ao_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS
        "float2 recompAoSampleAt(int2 p) { return ao_value.Load(int3(p, 0)).xy; }\n"
        RECOMP_AO_BLUR_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return recompAoBlur(p); }\n";
    const std::string apply =
        "[[vk::binding(0, 2)]] Texture2D<float4> ao_value : register(t0);\n"
        "[[vk::binding(0, 2)]] SamplerState ao_sampler : register(s0);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_VS
        RECOMP_AO_APPLY_HLSL
        "float4 ps_main(float4 p : SV_Position) : SV_Target { return recompAoApply(p.xy / ao_screen.xy); }\n";
    SDL_GPUColorTargetBlendState apply_blend{};
    apply_blend.enable_blend = true;
    apply_blend.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    apply_blend.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_COLOR;  // dst * occlusion
    apply_blend.color_blend_op = SDL_GPU_BLENDOP_ADD;
    apply_blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    apply_blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    apply_blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    const std::vector<std::string> linear_z_defines =
        reversed ? std::vector<std::string>{"RECOMP_AO_REVERSED_DEPTH=1"} : std::vector<std::string>{};
    presenter->ao_linear_z_pipeline = createFullscreenPipeline(presenter, linear_z, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_R16_FLOAT, nullptr, SDL_GPU_SAMPLECOUNT_1, linear_z_defines);
    presenter->ao_occlusion_pipeline = createFullscreenPipeline(presenter, occlusion, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
    presenter->ao_blur_pipeline = createFullscreenPipeline(presenter, blur, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
    presenter->ao_apply_pipeline = createFullscreenPipeline(presenter, apply, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, &apply_blend, presenter->msaa);
    if (presenter->ao_linear_z_pipeline != nullptr && presenter->ao_occlusion_pipeline != nullptr &&
        presenter->ao_blur_pipeline != nullptr && presenter->ao_apply_pipeline != nullptr) {
        const SDL_GPUTextureUsageFlags usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        for (SDL_GPUTexture *&texture : presenter->ao_texture) {
            texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                usage, width, height);
        }
        presenter->ao_linear_z_texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
            SDL_GPU_TEXTUREFORMAT_R16_FLOAT, usage, width, height);
    }
    if (presenter->ao_linear_z_pipeline == nullptr || presenter->ao_occlusion_pipeline == nullptr ||
        presenter->ao_blur_pipeline == nullptr || presenter->ao_apply_pipeline == nullptr ||
        presenter->ao_linear_z_texture == nullptr || presenter->ao_texture[0] == nullptr ||
        presenter->ao_texture[1] == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: ambient occlusion unavailable: %s\n", SDL_GetError());
        releaseAo(presenter);
        return false;
    }
    presenter->ao_width = width;
    presenter->ao_height = height;
    presenter->ao_samples = presenter->msaa;
    presenter->ao_depth_reversed = reversed;
    std::fprintf(stderr, "recomp d3d presenter: ambient occlusion %ux%u%s\n", width, height,
        reversed ? " (r16f depth)" : "");
    return true;
}

/* Applies one frame's occlusion to the main target's RGB. */
bool runAo(RecompD3dPresenter *presenter)
{
    presenter->ao_done = true;
    const bool replay = aoDepthReplay(presenter);
    const bool copy = presenter->msaa_count > 1u && !replay;
    if (copy && (presenter->ao_copy == nullptr || presenter->ao_copy_failed)) return false;
    if (replay && (presenter->ao_replay_depth == nullptr || presenter->ao_replay_failed)) return false;
    if (!recomp_ao_projection(presenter->ao_projection)) {
        if (!presenter->ao_reported) {
            presenter->ao_reported = true;
            std::fprintf(stderr, "recomp d3d presenter: ambient occlusion needs the scene's projection;"
                " this frame's draws carried none\n");
        }
        return false;
    }
    if (!ensureAo(presenter)) {
        presenter->ao = false;
        return false;
    }
    flushSegment(presenter);
    if (!presenter->motion.vectors || presenter->motion_done) presenter->segment.depth_copy = nullptr;
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) return false;
    RecompAoConstants constants = recomp_ao_constants(presenter->ao_projection,
        mainWidth(presenter), mainHeight(presenter), presenter->ao_width, presenter->ao_height, presenter->ao_fog);
    if (replay) recomp_ao_depth_source(constants, presenter->ao_width, presenter->ao_height);
    SDL_GPUTexture *const source = replay ? presenter->ao_replay_depth
        : copy ? presenter->ao_copy_resolved : presenter->main_depth;
    if (copy) {
        resolveDepthCopy(presenter);
    } else {
        flushPendingClearFor(presenter, source);
        // The next frame's replay starts from a clear.
        if (replay) presenter->ao_replay_started = false;
    }
    const SDL_GPUTextureSamplerBinding depth = {source, presenter->point_sampler};
    // Half-res linear view depth into ao_linear_z_texture.
    SDL_GPUColorTargetInfo target{};
    target.texture = presenter->ao_linear_z_texture;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->ao_linear_z_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &depth, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    // Occlusion from that depth into ao_texture[0].
    const SDL_GPUTextureSamplerBinding linear_z = {presenter->ao_linear_z_texture, presenter->point_sampler};
    target.texture = presenter->ao_texture[0];
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->ao_occlusion_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &linear_z, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    // Horizontal bilateral blur: ao_texture[0] -> ao_texture[1].
    constants.blur_step[0] = 1.0f;
    constants.blur_step[1] = 0.0f;
    const SDL_GPUTextureSamplerBinding blur_h = {presenter->ao_texture[0], presenter->point_sampler};
    target.texture = presenter->ao_texture[1];
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->ao_blur_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &blur_h, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    // Vertical bilateral blur: ao_texture[1] -> ao_texture[0].
    constants.blur_step[0] = 0.0f;
    constants.blur_step[1] = 1.0f;
    const SDL_GPUTextureSamplerBinding blur_v = {presenter->ao_texture[1], presenter->point_sampler};
    target.texture = presenter->ao_texture[0];
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->ao_blur_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &blur_v, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
    // Multiply the scene; the HUD and effects come after this pass.
    const SDL_GPUTextureSamplerBinding occlusion = {presenter->ao_texture[0], presenter->filter_sampler};
    target.texture = presenter->main_color;
    SDL_FColor pending_clear{};
    if (takeColorClear(presenter, presenter->main_color, pending_clear)) {
        target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.clear_color = pending_clear;
    } else {
        target.load_op = SDL_GPU_LOADOP_LOAD;
    }
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->ao_apply_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0u, &occlusion, 1u);
        SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
        markMainWritten(presenter);
    }
    return true;
}

void aoDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    recompD3dAoDrawBoundary(presenter->ao, presenter->ao_scene, presenter->ao_done,
        presenter->ao_projection, presenter->ao_fog, draw, layout, [&] { runAo(presenter); });
}

#endif
