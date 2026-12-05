// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's draw shaders and pipelines, built on first use or
   by the precompile thread and cached by key, included inside its anonymous
   namespace after the helpers they reuse. */
#ifndef DOA2U_RECOMP_D3D_SHADER_CACHE_SDL_H
#define DOA2U_RECOMP_D3D_SHADER_CACHE_SDL_H

/* What a draw shader returns: its color, or for occlusion counting one per
   fragment that survives its discards, or its color with the depth it writes
   in a second target (aoDepthCopy: raw R32F or reversed 1-z R16F), or
   nothing but its discards (aoReplayDepth's depth-only pass). */
enum DrawOutput : uint8_t { kOutputShaded, kOutputOne, kOutputDepthCopy, kOutputDepthCopyR16, kOutputDepthOnly };

/* The key of a draw's depth-only shader: the depth it rasterizes, without
   the scaled bias's SV_Depth (a few ulps at the occlusion size) or lighting. */
RecompD3dDrawShaderKey depthOnlyKey(RecompD3dDrawShaderKey key)
{
    key.scaled_depth_bias = key.sample_depth_bias = false;
    key.per_pixel_lighting = false;
    return key;
}

void drawShaderUniformCounts(const RecompD3dDrawShaderKey &key, const RecompD3dVertexLayout &layout,
    bool msl, uint32_t &vs_buffers, uint32_t &ps_buffers)
{
    const bool lit_fvf = !key.coverage_only && !key.program_count && recomp_d3d_draw_lit_layout(layout);
    if (!key.coverage_only && !key.program_count && layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT) {
        vs_buffers = 4u;
    } else if (lit_fvf) {
        vs_buffers = 3u;
    } else if (key.program_count != 0u) {
        vs_buffers = 2u;
    } else {
        vs_buffers = 1u;
    }
    /* Only per-pixel lighting reads the lighting block in the fragment shader. */
    if (key.projected_stages) {
        ps_buffers = 4u;
    } else if (lit_fvf && key.per_pixel_lighting) {
        ps_buffers = 3u;
    } else {
        ps_buffers = msl ? 2u : 1u;
    }
}

/* The draw shader's HLSL for one key and output, with SDL_GPU's bindings and
   the defines the host compile needs. A GPU device is not needed to build it,
   so the build's precompile pass uses this too. Failures are cached by callers. */
bool drawShaderSource(const RecompD3dDrawShaderKey &draw_key, uint8_t output, uint32_t samples,
    RecompShaderTarget target, RecompD3dVertexLayout &layout, std::string &hlsl,
    std::vector<std::string> &defines)
{
    if (!recomp_d3d_draw_shader_source(draw_key, layout, hlsl)) {
        if (draw_key.program_count) {
            std::fprintf(stderr, "recomp d3d presenter: vertex program untranslated fvf=%03x count=%u\n",
                draw_key.fvf, draw_key.program_count);
        }
        return false;
    }
    hlsl = recomp_shader_draw_bindings(hlsl);
    if (target == RecompShaderTarget::Msl) hlsl = recomp_shader_emulate_sampler_bias(hlsl);
    if (target == RecompShaderTarget::Dxil) hlsl = recomp_shader_keep_interpolants(hlsl);
    if (output == kOutputOne) {
        static const std::string result = "    return shaded;\n";
        const size_t at = hlsl.rfind(result);
        if (at == std::string::npos) return false;
        hlsl.replace(at, result.size(), "    return float4(1, 1, 1, 1);\n");
    }
    if ((output == kOutputDepthCopy || output == kOutputDepthCopyR16) &&
        !aoDepthCopySource(hlsl, output == kOutputDepthCopyR16)) return false;
    if (output == kOutputDepthOnly) {
        const size_t entry = hlsl.find("float4 ps_main(");
        if (entry == std::string::npos) return false;
        hlsl.replace(entry, 15u, "float4 ps_color(");
        /* Without discards the fragment does nothing. With them, the colour is
           read behind a test the constants never pass: the compiler keeps the
           discards and every interpolant (Direct3D 12 links them by register)
           but runs only what the discards read. */
        hlsl += draw_key.alpha_discard
            ? "\nvoid ps_main(VSOut input) {\n"
              "    float4 color = ps_color(input);\n"
              "    if (filter_flags.w < -1.0e30f && any(color != 0.0f)) discard;\n}\n"
            : "\nvoid ps_main(VSOut input) {}\n";
    }
    if (draw_key.sample_depth_bias) defines.push_back("RECOMP_SAMPLE_COUNT=" + std::to_string(samples));
    return true;
}

/* The cache key of draw_key's shader for one output, with samples as the MSAA
   count of a depth-bias key. A draw builds it once and varies only the output
   (withOutput, depthOnlyKey), so its program is hashed once. */
ShaderKey drawShaderKey(const RecompD3dDrawShaderKey &draw_key, uint8_t output, uint32_t samples)
{
    ShaderKey key;
    std::memset(static_cast<void *>(&key), 0, sizeof key);  // hashed and compared as bytes, padding included
    key.fvf = draw_key.fvf;
    key.program_count = draw_key.program_count;
    key.program_hash = draw_key.program_count ? hashBytes(draw_key.program, draw_key.program_count * 16u) : 0u;
    key.scaled_depth_bias = draw_key.scaled_depth_bias;
    key.sample_depth_bias = draw_key.sample_depth_bias;
    key.output = output;
    key.projected_stages = draw_key.projected_stages;
    key.alpha_discard = draw_key.alpha_discard;
    key.per_pixel_lighting = draw_key.per_pixel_lighting;
    key.samples = draw_key.sample_depth_bias ? samples : 0u;
    return key;
}

ShaderKey withOutput(ShaderKey key, uint8_t output)
{
    key.output = output;
    return key;
}

// What drawShaderKey(depthOnlyKey(draw_key), kOutputDepthOnly, ...) gives for draw_key's key.
ShaderKey depthOnlyKey(ShaderKey key)
{
    key.scaled_depth_bias = key.sample_depth_bias = 0u;
    key.per_pixel_lighting = false;
    key.output = kOutputDepthOnly;
    key.samples = 0u;
    return key;
}

/* The draw shader for draw_key at key, drawShaderKey's key of it. Failures
   are cached too, so a shader that cannot build is not retried every draw.
   In-flight keys are deduplicated across the render and precompile threads so
   the same key is never compiled twice. */
ShaderPair lookupShaders(RecompD3dPresenter *presenter, const RecompD3dDrawShaderKey &draw_key,
    const ShaderKey &key, bool use_owner_cache = true)
{
    const uint8_t output = key.output;
    const uint32_t samples = key.samples;
    const bool cacheable = use_owner_cache && output < 5u;
    if (cacheable && presenter->last_shader_valid[output] &&
        std::memcmp(&key, &presenter->last_shader_key[output], sizeof key) == 0) {
        return presenter->last_shader_pair[output];
    }
    {
        std::unique_lock<std::mutex> lock(presenter->shader_lock);
        for (;;) {
            const auto found = presenter->shaders.find(key);
            if (found != presenter->shaders.end()) {
                const ShaderPair hit = found->second;
                lock.unlock();
                if (cacheable) {
                    presenter->last_shader_valid[output] = true;
                    presenter->last_shader_key[output] = key;
                    presenter->last_shader_pair[output] = hit;
                }
                return hit;
            }
            if (presenter->shaders_in_flight.find(key) == presenter->shaders_in_flight.end()) {
                presenter->shaders_in_flight.insert(key);
                break;
            }
            presenter->shader_ready.wait(lock);
        }
    }
    struct InFlightGuard {
        RecompD3dPresenter *presenter;
        const ShaderKey &key;
        bool active = true;
        ~InFlightGuard()
        {
            if (!active) return;
            std::lock_guard<std::mutex> lock(presenter->shader_lock);
            presenter->shaders_in_flight.erase(key);
            presenter->shader_ready.notify_all();
        }
    } guard{presenter, key};
    const auto start = std::chrono::steady_clock::now();
    ShaderPair pair;
    std::string hlsl;
    std::vector<std::string> defines;
    if (drawShaderSource(draw_key, output, samples, presenter->shader_target, pair.layout, hlsl, defines)) {
        uint32_t vs_buffers = 1u, ps_buffers = 1u;
        drawShaderUniformCounts(draw_key, pair.layout, presenter->shader_target == RecompShaderTarget::Msl,
            vs_buffers, ps_buffers);
        // An opaque depth-only fragment is empty, so it declares no samplers or uniforms.
        const bool empty_fragment = output == kOutputDepthOnly && !draw_key.alpha_discard;
        if (empty_fragment) ps_buffers = 0u;
        pair.ps_buffers = ps_buffers;
        pair.vertex = createShader(presenter, hlsl, true, defines, 0u, vs_buffers);
        pair.fragment = pair.vertex
            ? createShader(presenter, hlsl, false, defines, empty_fragment ? 0u : 4u, ps_buffers) : nullptr;
        if (pair.fragment == nullptr && pair.vertex != nullptr) {
            SDL_ReleaseGPUShader(presenter->device, pair.vertex);
            pair.vertex = nullptr;
        }
    }
    std::fprintf(stderr, "recomp d3d presenter: draw shader fvf=0x%03X program=%u%s%s in %lld ms\n",
        draw_key.fvf, draw_key.program_count, output == kOutputOne ? " count"
            : output == kOutputDepthCopy ? " depth copy"
            : output == kOutputDepthCopyR16 ? " depth copy r16"
            : output == kOutputDepthOnly ? " depth only" : "",
        pair.vertex != nullptr ? "" : " failed",
        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count()));
    ShaderPair result;
    {
        std::lock_guard<std::mutex> lock(presenter->shader_lock);
        presenter->shaders_in_flight.erase(key);
        guard.active = false;
        const auto inserted = presenter->shaders.emplace(key, pair);
        if (!inserted.second) {
            if (pair.vertex) SDL_ReleaseGPUShader(presenter->device, pair.vertex);
            if (pair.fragment) SDL_ReleaseGPUShader(presenter->device, pair.fragment);
        }
        result = inserted.first->second;
        presenter->shader_ready.notify_all();
    }
    if (cacheable) {
        presenter->last_shader_valid[output] = true;
        presenter->last_shader_key[output] = key;
        presenter->last_shader_pair[output] = result;
    }
    return result;
}

ShaderPair lookupShaders(RecompD3dPresenter *presenter, const RecompD3dDrawShaderKey &draw_key,
    uint8_t output, uint32_t samples, bool use_owner_cache = true)
{
    return lookupShaders(presenter, draw_key, drawShaderKey(draw_key, output, samples), use_owner_cache);
}

/* ponytail: unlisted FVFs still compile on first use.
   The quality arguments are a snapshot from creation: applyQuality changes the live ones. */
void precompileDrawShaders(RecompD3dPresenter *presenter, bool scaled, uint32_t samples, bool depth_copy)
{
    const auto start = std::chrono::steady_clock::now();
    unsigned compiled = 0u;
    // aoDepthReplay for the snapshot (depth_copy already means MSAA).
    const bool replay = presenter->ao_depth_replay && !presenter->motion.vectors;
    const uint8_t copy_output = presenter->motion.vectors ? kOutputDepthCopy : kOutputDepthCopyR16;
    recomp_d3d_for_each_boot_shader(&presenter->config, scaled, samples,
        [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
            if (presenter->precompile_stop.load()) return false;
            compiled += lookupShaders(presenter, key, output, samples, false).vertex != nullptr;
            if (depth_copy && output == kOutputShaded) {
                compiled += (replay ? lookupShaders(presenter, depthOnlyKey(key), kOutputDepthOnly, 1u, false)
                    : lookupShaders(presenter, key, copy_output, samples, false)).vertex != nullptr;
            }
            return true;
        });
    std::fprintf(stderr, "recomp d3d presenter: precompiled %u draw shaders in %lld ms\n", compiled,
        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count()));
}

/* Vertex inputs in the shader's VSIn order, which recomp_shader_draw_bindings
   numbers from zero. */
uint32_t vertexAttributes(const RecompD3dVertexLayout &layout,
    SDL_GPUVertexAttribute (&attributes)[8])
{
    uint32_t count = 0u;
    const auto add = [&](SDL_GPUVertexElementFormat format, uint32_t offset) {
        attributes[count] = {count, 0u, format, offset};
        ++count;
    };
    add(layout.pretransformed ? SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 : SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
        layout.position_offset);
    if (layout.blend_weight_count != 0u) {
        const SDL_GPUVertexElementFormat formats[] = {SDL_GPU_VERTEXELEMENTFORMAT_FLOAT,
            SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3};
        add(formats[layout.blend_weight_count - 1u], 12u);
    }
    if (layout.normal_offset != RECOMP_D3D_FVF_ABSENT) add(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, layout.normal_offset);
    if (layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT) add(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, layout.diffuse_offset);
    const uint32_t texture_coords = layout.texcoord_count == 4u ? 4u
        : layout.texcoord_count == 2u ? 2u : (layout.texcoord_count != 0u ? 1u : 0u);
    for (uint32_t i = 0u; i < texture_coords; ++i) {
        add(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, layout.texcoord_offset + i * 8u);
    }
    return count;
}

struct PipelineState {
    const RecompD3dPresenterDrawCommand *draw;
    ShaderPair shaders;
    uint32_t fvf;
    uint32_t stride;
    SDL_GPUPrimitiveType primitive;
    RecompD3dCullMode cull;
    SDL_GPUTextureFormat color_format;
    SDL_GPUTextureFormat depth_format;  // INVALID without depth
    SDL_GPUSampleCount samples;
    float slope_bias;
    bool count_pass;
    bool depth_copy;  // a second R32_FLOAT target takes the depth the draw writes (aoDepthCopy)
    bool depth_only;  // no color target and no stencil (aoReplayDepth); color_format is INVALID
};

SDL_GPUGraphicsPipeline *lookupPipeline(RecompD3dPresenter *presenter, const PipelineState &state)
{
    const RecompD3dPresenterDrawCommand &draw = *state.draw;
    PipelineKey key;
    std::memset(static_cast<void *>(&key), 0, sizeof key);
    key.vertex = state.shaders.vertex;
    key.fragment = state.shaders.fragment;
    key.stride = state.stride;
    key.primitive = state.primitive;
    key.cull = state.cull;
    key.color_format = state.color_format;
    key.depth_format = state.depth_format;
    key.samples = state.samples;
    key.depth_bias = draw.depth_bias;
    key.slope_bias = state.slope_bias;
    key.count_pass = state.count_pass;
    key.depth_copy = state.depth_copy;
    key.depth_copy_format = state.depth_copy ? static_cast<uint8_t>(presenter->ao_copy_format) : 0u;
    key.depth_test = draw.depth.depth_test_enable;
    key.depth_write = draw.depth.depth_write_enable && !state.count_pass;
    key.depth_func = static_cast<uint8_t>(draw.depth.depth_func);
    key.stencil_enable = draw.depth.stencil_enable && !state.depth_only;
    if (key.stencil_enable) {
        key.stencil_read = static_cast<uint8_t>(draw.depth.stencil_read_mask);
        key.stencil_write = state.count_pass ? 0u : static_cast<uint8_t>(draw.depth.stencil_write_mask);
        key.stencil_func = static_cast<uint8_t>(draw.depth.stencil_func);
        key.stencil_fail = static_cast<uint8_t>(draw.depth.stencil_fail);
        key.stencil_zfail = static_cast<uint8_t>(draw.depth.stencil_zfail);
        key.stencil_pass = static_cast<uint8_t>(draw.depth.stencil_pass);
    }
    if (state.count_pass) {
        key.blend_enable = 1u;
        key.write_mask = 0x1u;
    } else if (!state.depth_only) {
        key.blend_enable = draw.blend.blend_enable;
        key.write_mask = draw.blend.color_write_mask;
        if (key.blend_enable) {
            key.src_factor = static_cast<uint8_t>(draw.blend.src_factor);
            key.dst_factor = static_cast<uint8_t>(draw.blend.dst_factor);
            key.blend_op = static_cast<uint8_t>(draw.blend.op);
        }
    }
    const unsigned cache_slot = state.count_pass ? 1u : state.depth_only ? 2u : 0u;
    if (presenter->last_pipeline_valid[cache_slot] &&
        std::memcmp(&key, &presenter->last_pipeline_key[cache_slot], sizeof key) == 0) {
        return presenter->last_pipeline[cache_slot];
    }
    const auto found = presenter->pipelines.find(key);
    if (found != presenter->pipelines.end()) {
        presenter->last_pipeline_valid[cache_slot] = true;
        presenter->last_pipeline_key[cache_slot] = key;
        presenter->last_pipeline[cache_slot] = found->second;
        return found->second;
    }

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = state.shaders.vertex;
    info.fragment_shader = state.shaders.fragment;
    info.primitive_type = state.primitive;
    info.multisample_state.sample_count = state.samples;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    /* D3D11's BACK culling with FrontCounterClockwise for CULL_CLOCKWISE. */
    info.rasterizer_state.cull_mode = state.cull == RECOMP_D3D_CULL_NONE
        ? SDL_GPU_CULLMODE_NONE : SDL_GPU_CULLMODE_BACK;
    info.rasterizer_state.front_face = state.cull == RECOMP_D3D_CULL_CLOCKWISE
        ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = true;
    if (draw.depth_bias != 0 || state.slope_bias != 0.0f) {
        info.rasterizer_state.enable_depth_bias = true;
        info.rasterizer_state.depth_bias_constant_factor = static_cast<float>(draw.depth_bias);
        info.rasterizer_state.depth_bias_slope_factor = state.slope_bias;
    }
    info.depth_stencil_state.enable_depth_test = key.depth_test;
    info.depth_stencil_state.enable_depth_write = key.depth_write;
    info.depth_stencil_state.compare_op = hostCompareOp(draw.depth.depth_func);
    info.depth_stencil_state.enable_stencil_test = key.stencil_enable;
    if (key.stencil_enable) {
        info.depth_stencil_state.compare_mask = key.stencil_read;
        info.depth_stencil_state.write_mask = key.stencil_write;
        SDL_GPUStencilOpState &face = info.depth_stencil_state.front_stencil_state;
        face.fail_op = hostStencilOp(draw.depth.stencil_fail);
        face.pass_op = hostStencilOp(draw.depth.stencil_pass);
        face.depth_fail_op = hostStencilOp(draw.depth.stencil_zfail);
        face.compare_op = hostCompareOp(draw.depth.stencil_func);
        info.depth_stencil_state.back_stencil_state = face;
    }
    SDL_GPUColorTargetDescription color{};
    color.format = state.color_format;
    color.blend_state.enable_color_write_mask = true;
    color.blend_state.color_write_mask = key.write_mask;
    if (state.count_pass) {
        color.blend_state.enable_blend = true;
        color.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        color.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    } else if (key.blend_enable) {
        color.blend_state.enable_blend = true;
        color.blend_state.src_color_blendfactor = hostBlendFactor(draw.blend.src_factor, false);
        color.blend_state.dst_color_blendfactor = hostBlendFactor(draw.blend.dst_factor, false);
        color.blend_state.color_blend_op = hostBlendOp(draw.blend.op);
        color.blend_state.src_alpha_blendfactor = hostBlendFactor(draw.blend.src_factor, true);
        color.blend_state.dst_alpha_blendfactor = hostBlendFactor(draw.blend.dst_factor, true);
        color.blend_state.alpha_blend_op = hostBlendOp(draw.blend.op);
    }
    SDL_GPUColorTargetDescription colors[2] = {color, {}};
    if (state.depth_copy) {
        // Only a fragment that writes the depth target writes the copy.
        colors[1].format = presenter->ao_copy_format;
        colors[1].blend_state.enable_color_write_mask = true;
        colors[1].blend_state.color_write_mask = key.depth_test && key.depth_write ? SDL_GPU_COLORCOMPONENT_R : 0u;
    }
    info.target_info.color_target_descriptions = colors;
    info.target_info.num_color_targets = state.depth_only ? 0u : state.depth_copy ? 2u : 1u;
    info.target_info.has_depth_stencil_target = state.depth_format != SDL_GPU_TEXTUREFORMAT_INVALID;
    info.target_info.depth_stencil_format = state.depth_format;

    SDL_GPUVertexBufferDescription buffer{};
    buffer.slot = 0u;
    buffer.pitch = state.stride;
    buffer.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attributes[8]{};
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1u;
    info.vertex_input_state.vertex_attributes = attributes;
    info.vertex_input_state.num_vertex_attributes =
        vertexAttributes(state.shaders.layout, attributes);

    const auto start = std::chrono::steady_clock::now();
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(presenter->device, &info);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    if (ms >= 20) {
        std::fprintf(stderr, "recomp d3d presenter: slow pipeline fvf=0x%03X in %lld ms (%zu cached)\n",
            state.fvf, static_cast<long long>(ms), presenter->pipelines.size());
    }
    if (pipeline == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: draw pipeline fvf=0x%08X failed: %s\n",
            state.fvf, SDL_GetError());
    }
    // Like the D3D11 backend, a failed state is not retried every draw.
    presenter->pipelines.emplace(key, pipeline);
    presenter->last_pipeline_valid[cache_slot] = true;
    presenter->last_pipeline_key[cache_slot] = key;
    presenter->last_pipeline[cache_slot] = pipeline;
    return pipeline;
}

#endif
