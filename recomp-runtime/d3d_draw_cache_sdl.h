// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's draw cache. What resolving a draw gave
   (ResolvedDraw: shaders, textures, samplers, pipelines and bindings) goes to
   a later draw while the state it was resolved in still holds (stillValid),
   which then skips validation and every lookup. It comes from the same record
   on an earlier pass of the packet being replayed (ReplayDraw, named by
   d3d_backend_replay_draw), or from the previous replayed fixed-function draw
   when this one's state equals it (LastDraw), which also lends its constants.
   A replayed draw's own vertex and index bytes upload once per packet into
   packet geometry (usePacketGeometry). Only main-target draws outside
   visibility tests take part, and one that samples a render target, the frame
   buffer or linear BGRA (rewritten in place) resolves again every time.
   RECOMP_D3D_REPLAY_CACHE=0 names no record, which turns all of it off.
   Included inside the presenter's anonymous namespace after the helpers it reuses. */
#ifndef DOA2U_RECOMP_D3D_DRAW_CACHE_SDL_H
#define DOA2U_RECOMP_D3D_DRAW_CACHE_SDL_H

// Smaller replayed draws keep merging in the ring; larger ones upload once per packet.
constexpr uint32_t kPacketMinVertexBytes = 256u, kPacketMinIndices = 18u;

/* The cache's view of one draw. */
struct DrawLookup {
    ReplayDraw *slot = nullptr;  // its record, while a packet replays
    bool cacheable = false;      // a replayed main-target draw outside a visibility test
    bool consecutive = false;    // cacheable and fixed-function: it takes part in LastDraw
    bool same_state = false;     // LastDraw holds its state
    const ResolvedDraw *cached = nullptr;  // what it may take, if stillValid agrees once its target is bound
};

// Whether r was resolved in this packet replay and nothing it names has retired since.
bool fresh(const RecompD3dPresenter *presenter, const ResolvedDraw &r, bool per_pixel_lighting)
{
    return r.serial != 0u && r.serial == presenter->replay_serial &&
        r.generation == presenter->resource_generation && r.per_pixel_lighting == per_pixel_lighting;
}

/* Takes the record d3d_backend_replay_draw named for this draw and finds what
   it may reuse. A draw outside LastDraw's state becomes its new state. */
DrawLookup lookupDraw(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw)
{
    DrawLookup lookup;
    if (presenter->replay_index == UINT32_MAX) return lookup;
    const uint32_t index = std::exchange(presenter->replay_index, UINT32_MAX);
    if (index >= presenter->replay_draws.size()) presenter->replay_draws.resize(index + 1u);
    lookup.slot = &presenter->replay_draws[index];
    // Counted draws feed a visibility test, and offscreen draws resolve and track their targets.
    lookup.cacheable = !presenter->visibility_open && !draw.target.offscreen;
    if (!lookup.cacheable) return lookup;
    const bool per_pixel_lighting = recomp_d3d_draw_per_pixel_lighting();
    const ReplayDraw &slot = *lookup.slot;
    if (fresh(presenter, slot.resolved, per_pixel_lighting) && slot.fvf == draw.fvf &&
        slot.primitive_type == draw.primitive_type && slot.index_count == draw.index_count &&
        slot.vertex_count == draw.vertex_count && slot.vertex_stride == draw.vertex_stride) {
        lookup.cached = &slot.resolved;
    }
    lookup.consecutive = draw.program_count == 0u;
    if (!lookup.consecutive) return lookup;
    LastDraw &last = presenter->last_draw;
    lookup.same_state = last.valid && last.per_pixel_lighting == per_pixel_lighting &&
        recompD3dSameDrawState(draw, last.draw);
    if (!lookup.same_state) {
        recompD3dCopyDrawCommandForSubmit(last.draw, draw);
        last.valid = true;
        last.per_pixel_lighting = per_pixel_lighting;
        last.resolved.serial = 0u;
        last.constants_valid = false;
    } else if (lookup.cached == nullptr && fresh(presenter, last.resolved, per_pixel_lighting)) {
        lookup.cached = &last.resolved;
    }
    return lookup;
}

/* Whether r still holds for a draw bound to bound, once useTarget has run:
   nothing it names retired, no visibility test open, the same target, size,
   scale and samples, and the same ambient occlusion progress and depth sinks. */
bool stillValid(const RecompD3dPresenter *presenter, const ResolvedDraw &r, const BoundTarget &bound)
{
    return r.generation == presenter->resource_generation && !presenter->visibility_open &&
        bound.color == r.color && bound.depth == r.depth &&
        bound.host_width == r.host_width && bound.host_height == r.host_height &&
        bound.scale_x == r.scale_x && bound.scale_y == r.scale_y && bound.samples == r.samples &&
        presenter->ao_done == r.ao_done && presenter->segment.depth_copy == r.depth_copy &&
        presenter->segment.replay_depth == r.replay_depth;
}

/* Resolves draw against its target: shaders, scissor, textures, pipelines,
   samplers and bindings, and the state they were resolved in. track_host
   notes a sampled render target, frame buffer or linear BGRA texture. */
RecompD3dPresenterError resolveDraw(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout, bool track_host, BoundTarget &bound, ResolvedDraw &out)
{
    const bool geometry_line = recomp_d3d_draw_geometry_line(draw);
    SDL_GPUPrimitiveType primitive;
    switch (draw.primitive_type) {
    case 2u:
        primitive = geometry_line ? SDL_GPU_PRIMITIVETYPE_TRIANGLELIST : SDL_GPU_PRIMITIVETYPE_LINELIST;
        break;
    case 6u:
        primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
        break;
    default:
        /* SDL_GPU has no triangle fan; fans become a list (expandGeometry). */
        primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        break;
    }
    out.layout = layout;
    out.scaled_slope = presenter->scale != 1.0f &&
        (!draw.target.offscreen || (draw.target.color.width == presenter->config.width &&
            draw.target.color.height == presenter->config.height)) &&
        draw.slope_scaled_depth_bias != 0.0f;
    // Native bias keeps pixel-rate shading and early-Z; the shader path is exact per guest pixel.
    out.scaled_bias = out.scaled_slope && !presenter->native_depth_bias;
    // Widened lines draw as the pretransformed XYZRHW|DIFFUSE triangles they expand to.
    const uint32_t shader_fvf = geometry_line ? 0x44u : draw.fvf;
    /* Opaque draws take the discard-free shader so the GPU keeps early-Z/Hi-Z. */
    const RecompD3dDrawShaderKey shader_key{shader_fvf, draw.program_count,
        draw.program_count != 0u && draw.program != nullptr ? draw.program->tokens : nullptr, false,
        out.scaled_bias, out.scaled_bias && presenter->msaa_count > 1u, draw.projected_stage_count != 0u,
        recomp_d3d_draw_uses_discard(draw), recomp_d3d_draw_uses_per_pixel_lighting(draw)};
    const ShaderKey key = drawShaderKey(shader_key, kOutputShaded, presenter->msaa_count);
    const ShaderPair shaders = lookupShaders(presenter, shader_key, key);
    if (shaders.vertex == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;

    const RecompD3dPresenterError target_error = bindTarget(presenter, draw.target, bound);
    if (target_error != RECOMP_D3D_PRESENTER_OK) return target_error;
    if (presenter->perf.enabled && bound.entry != nullptr && !bound.entry->draw_logged) {
        bound.entry->draw_logged = true;
        std::fprintf(stderr, "recomp d3d presenter: render target 0x%08X %ux%u msaa=%u depth=%d\n",
            bound.entry->desc.data, bound.entry->desc.width, bound.entry->desc.height,
            1u << static_cast<unsigned>(bound.samples), bound.depth != nullptr ? 1 : 0);
    }
    SDL_Rect scissor{0, 0, static_cast<int>(bound.host_width), static_cast<int>(bound.host_height)};
    if (draw.has_scissor) {
        if (draw.scissor[0] < 0 || draw.scissor[1] < 0 ||
            draw.scissor[2] < draw.scissor[0] || draw.scissor[3] < draw.scissor[1])
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        double edges[4];
        for (unsigned i = 0u; i < 4u; ++i) {
            edges[i] = draw.scissor[i] * static_cast<double>(i % 2u == 0u ? bound.scale_x : bound.scale_y);
            if (!std::isfinite(edges[i]) || edges[i] > 32767.0) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            edges[i] = std::floor(edges[i] + 0.5);
        }
        // Metal requires the scissor inside the target.
        const int left = static_cast<int>(std::min<double>(edges[0], bound.host_width));
        const int top = static_cast<int>(std::min<double>(edges[1], bound.host_height));
        const int right = static_cast<int>(std::min<double>(edges[2], bound.host_width));
        const int bottom = static_cast<int>(std::min<double>(edges[3], bound.host_height));
        scissor = {left, top, right - left, bottom - top};
    }
    if (draw.has_texture) {
        const RenderTargetEntry *sampled = findRenderTarget(presenter, draw.texture);
        if (sampled != nullptr && sampled->render == bound.color) {
            std::fprintf(stderr, "recomp d3d presenter: cannot sample active render target data=0x%08X\n",
                draw.texture.data);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    useTarget(presenter, bound.color, bound.depth);
    out.drawn = shaders;
    if (presenter->segment.depth_copy != nullptr) {
        const uint8_t copy_output = presenter->ao_copy_reversed ? kOutputDepthCopyR16 : kOutputDepthCopy;
        out.drawn = lookupShaders(presenter, shader_key, withOutput(key, copy_output));
        if (out.drawn.vertex == nullptr) {
            dropAoDepthSink(presenter, bound.color, bound.depth, AoDepthSink::Copy);
            out.drawn = shaders;
        }
    }

    SDL_GPUTexture *texture = nullptr, *mask = nullptr, *bump = nullptr;
    const RecompD3dPresenterError texture_error = recompD3dResolveDrawTextures(
        draw, layout,
        [&](const RecompD3dTextureSample &sample) {
            // Sampling a target resolves it, and 0x12 linear BGRA updates in place mid-frame.
            if (track_host && (sample.desc.format_byte == 0x12u || sample.is_backbuffer ||
                    findRenderTarget(presenter, sample.desc) != nullptr))
                out.host_texture = true;
            return lookupTexture(presenter, sample);
        },
        [](SDL_GPUTexture *) {}, [](SDL_GPUTexture *) {},
        texture, mask, bump);
    if (texture_error != RECOMP_D3D_PRESENTER_OK) return texture_error;
    out.has_texture = texture != nullptr;

    PipelineState state{};
    state.draw = &draw;
    state.shaders = out.drawn;
    state.depth_copy = presenter->segment.depth_copy != nullptr;
    state.fvf = shader_fvf;
    state.stride = geometry_line ? static_cast<uint32_t>(sizeof(WideVertex)) : draw.vertex_stride;
    state.primitive = primitive;
    state.cull = geometry_line ? RECOMP_D3D_CULL_NONE : draw.cull_mode;
    state.color_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    state.depth_format = bound.depth != nullptr ? presenter->depth_format : SDL_GPU_TEXTUREFORMAT_INVALID;
    state.samples = bound.samples;
    state.slope_bias = out.scaled_bias ? 0.0f
        : out.scaled_slope ? recomp_d3d_native_slope_bias(draw.slope_scaled_depth_bias, bound.scale_x, bound.scale_y)
        : draw.slope_scaled_depth_bias;
    out.pipeline = lookupPipeline(presenter, state);
    if (out.pipeline == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    // Only depth-writing draws without stencil tests write ambient occlusion's depth.
    const bool stencil_tested = draw.depth.stencil_enable && draw.depth.stencil_func != RECOMP_D3D_COMPARE_ALWAYS;
    if (presenter->segment.replay_depth != nullptr && draw.depth.depth_test_enable &&
        draw.depth.depth_write_enable && !stencil_tested) {
        PipelineState replay_state = state;
        replay_state.shaders = lookupShaders(presenter, depthOnlyKey(shader_key), depthOnlyKey(key));
        replay_state.depth_only = true;
        replay_state.color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
        replay_state.depth_format = presenter->ao_replay_format;
        replay_state.samples = SDL_GPU_SAMPLECOUNT_1;
        out.replay_fragment = replay_state.shaders.ps_buffers != 0u;
        if (replay_state.shaders.vertex != nullptr) out.replay_pipeline = lookupPipeline(presenter, replay_state);
        if (out.replay_pipeline == nullptr) dropAoDepthSink(presenter, bound.color, bound.depth, AoDepthSink::Replay);
    }

    const bool volume = draw.texture.volume_depth != 0u;
    DrawBindings &bindings = out.bindings;
    bindings.textures[0] = !volume && texture != nullptr ? texture : presenter->white_texture;
    bindings.textures[1] = mask != nullptr ? mask : presenter->white_texture;
    bindings.textures[2] = bump != nullptr ? bump : presenter->white_texture;
    bindings.textures[3] = volume && texture != nullptr ? texture : presenter->white_volume;
    bindings.samplers[0] = draw.four_tap_filter || draw.has_alpha_mask ||
            (draw.program_count && (!draw.address_u || !draw.address_v))
        ? presenter->filter_sampler
        : lookupDrawSampler(presenter, draw.address_u, draw.address_v, draw.point_min_filter,
            draw.point_mag_filter, draw.point_mip_filter, draw.mip_lod_bias,
            volume ? draw.address_w : 1u);
    bindings.samplers[1] = draw.program_alpha_mask ? presenter->program_mask_sampler
        : draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env ||
            draw.projected_stage_count != 0u
        ? lookupDrawSampler(presenter, draw.reflection_address_u, draw.reflection_address_v,
            false, false, draw.reflection_point_mip_filter, draw.reflection_mip_lod_bias)
        : presenter->filter_sampler;
    bindings.samplers[2] = draw.reflection_stage2 || draw.projected_stage_count != 0u
        ? lookupDrawSampler(presenter, draw.reflection_stage2_address_u, draw.reflection_stage2_address_v,
            false, false, draw.reflection_stage2_point_mip_filter, draw.reflection_stage2_mip_lod_bias)
        : draw.bump_env ? lookupDrawSampler(presenter, draw.bump_address_u, draw.bump_address_v,
            false, false, false, 0.0f)
        : presenter->filter_sampler;
    // The volume samples with the stage-0 sampler, as guest_sampler on D3D11.
    bindings.samplers[3] = bindings.samplers[0];
    // The LOD bias each chosen sampler carries; Metal applies it in the shader.
    const auto biasOf = [&](unsigned slot, float bias) {
        bindings.sampler_bias[slot] = bindings.samplers[slot] == presenter->filter_sampler ||
            bindings.samplers[slot] == presenter->program_mask_sampler ? 0.0f : bias;
    };
    biasOf(0u, draw.mip_lod_bias);
    biasOf(1u, draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env ||
        draw.projected_stage_count != 0u ? draw.reflection_mip_lod_bias : 0.0f);
    biasOf(2u, draw.reflection_stage2 || draw.projected_stage_count != 0u
        ? draw.reflection_stage2_mip_lod_bias : 0.0f);
    bindings.sampler_bias[3] = bindings.sampler_bias[0];
    for (SDL_GPUSampler *sampler : bindings.samplers) {
        if (sampler == nullptr) {
            // Each later draw repeats it; the worker's decline line counts them.
            static bool logged = false;
            if (!logged) std::fprintf(stderr, "recomp d3d presenter: sampler create failed: %s\n", SDL_GetError());
            logged = true;
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }
    float blend_factor[4];
    recompD3dBlendConstant(draw.blend, blend_factor);
    bindings.blend_constants = {blend_factor[0], blend_factor[1], blend_factor[2], blend_factor[3]};
    /* D3D8 maps clip space onto the viewport and clips there, so a sub-rect
       viewport (the select-screen portrait) must not reach the full target. */
    const bool sub_viewport = draw.has_transform && !draw.program_count && draw.viewport[2] > 0.0f;
    bindings.viewport = sub_viewport
        ? SDL_GPUViewport{draw.viewport[0] * bound.scale_x, draw.viewport[1] * bound.scale_y,
            draw.viewport[2] * bound.scale_x, draw.viewport[3] * bound.scale_y, draw.viewport[4], draw.viewport[5]}
        : SDL_GPUViewport{0.0f, 0.0f, static_cast<float>(bound.host_width),
            static_cast<float>(bound.host_height), 0.0f, 1.0f};
    bindings.scissor = scissor;
    out.merge_mode = primitive == SDL_GPU_PRIMITIVETYPE_TRIANGLELIST ? 1u
        : primitive == SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP ? 2u : 0u;
    out.writes_ds = bound.depth != nullptr &&
        (draw.depth.depth_write_enable || (draw.depth.stencil_enable && draw.depth.stencil_write_mask != 0u));
    // An open visibility test counts the draw in its count segment, in the same state.
    if (presenter->visibility_open) {
        const ShaderPair counting = lookupShaders(presenter, shader_key, withOutput(key, kOutputOne));
        PipelineState count_state = state;
        count_state.shaders = counting;
        count_state.color_format = kCountFormat;
        count_state.count_pass = true;
        count_state.depth_copy = false;
        out.count_pipeline = counting.vertex != nullptr ? lookupPipeline(presenter, count_state) : nullptr;
        out.count_ps_buffers = counting.ps_buffers;
    }

    out.serial = presenter->replay_serial;
    out.generation = presenter->resource_generation;
    out.per_pixel_lighting = recomp_d3d_draw_per_pixel_lighting();
    out.color = bound.color;
    out.depth = bound.depth;
    out.host_width = bound.host_width;
    out.host_height = bound.host_height;
    out.scale_x = bound.scale_x;
    out.scale_y = bound.scale_y;
    out.samples = bound.samples;
    out.ao_done = presenter->ao_done;
    out.depth_copy = presenter->segment.depth_copy;
    out.replay_depth = presenter->segment.replay_depth;
    return RECOMP_D3D_PRESENTER_OK;
}

/* Keeps what draw resolved, or took from LastDraw, in its record for the
   packet's later passes, and what it resolved in LastDraw for the next draw
   in its state, unless resolving it retired something. */
void keepResolved(RecompD3dPresenter *presenter, const DrawLookup &lookup, const RecompD3dPresenterDrawCommand &draw,
    const ResolvedDraw &resolved, uint64_t generation_before)
{
    if (lookup.slot == nullptr) return;
    ReplayDraw &slot = *lookup.slot;
    if (!lookup.cacheable || resolved.host_texture) {
        slot.resolved.serial = 0u;
        return;
    }
    slot.resolved = resolved;
    slot.fvf = draw.fvf;
    slot.primitive_type = draw.primitive_type;
    slot.index_count = draw.index_count;
    slot.vertex_count = draw.vertex_count;
    slot.vertex_stride = draw.vertex_stride;
    if (lookup.consecutive && presenter->resource_generation == generation_before)
        presenter->last_draw.resolved = resolved;
}

/* Binds draw's target and takes lookup.cached if it still holds there, or
   resolves draw; either way keeps the result for later draws. hit says it
   took a cached resolution. */
RecompD3dPresenterError takeResolvedDraw(RecompD3dPresenter *presenter, const DrawLookup &lookup,
    const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout, BoundTarget &bound,
    ResolvedDraw &resolved, bool &hit)
{
    uint64_t *const counts = presenter->perf.counts;
    const uint64_t generation = presenter->resource_generation;
    if (lookup.cached != nullptr) {
        const RecompD3dPresenterError error = bindTarget(presenter, draw.target, bound);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        useTarget(presenter, bound.color, bound.depth);
        if (stillValid(presenter, *lookup.cached, bound)) {
            hit = true;
            resolved = *lookup.cached;
            const bool replayed = lookup.cached == &lookup.slot->resolved;
            ++counts[replayed ? kReplayHits : kConsecutiveHits];
            if (!replayed) keepResolved(presenter, lookup, draw, resolved, generation);
            return RECOMP_D3D_PRESENTER_OK;
        }
    }
    ++counts[kResolves];
    const RecompD3dPresenterError error = resolveDraw(presenter, draw, layout, lookup.cacheable, bound, resolved);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    keepResolved(presenter, lookup, draw, resolved, generation);
    return RECOMP_D3D_PRESENTER_OK;
}

/* A draw's constants, and for a widened line the transform its vertices take
   while constants.core holds identity (expandGeometry). */
struct DrawConstants {
    RecompD3dDrawConstants *values = nullptr;
    float *line_transform = nullptr;
    RecompD3dDrawConstants local;  // a draw outside LastDraw's
    float local_line[16];
};

/* Fills out for draw. A draw in LastDraw's state takes its constants when the
   matrices, target state, texture and bias match, except a textured
   pretransformed draw: recomp_d3d_draw_uv_clamp reads its own vertices.
   LastDraw's draws compute into it for the next. False declines the draw. */
bool resolveConstants(RecompD3dPresenter *presenter, const DrawLookup &lookup, const RecompD3dPresenterDrawCommand &draw,
    const ResolvedDraw &resolved, const RecompD3dDrawTargetState &target_state, DrawConstants &out)
{
    LastDraw &last = presenter->last_draw;
    out.values = lookup.consecutive ? &last.constants : &out.local;
    out.line_transform = lookup.consecutive ? last.line_transform : out.local_line;
    if (lookup.same_state && last.constants_valid && !(resolved.layout.pretransformed && resolved.has_texture) &&
        recompD3dSameDrawMatrices(draw, last.draw) && last.constants_texture == resolved.has_texture &&
        last.constants_bias == resolved.scaled_bias &&
        std::memcmp(&last.target_state, &target_state, sizeof target_state) == 0) {
        ++presenter->perf.counts[kConstantsHits];
        return true;
    }
    if (lookup.consecutive) {
        last.constants_valid = false;
        recompD3dCopyDrawMatrices(last.draw, draw);
    }
    RecompD3dDrawConstants &constants = *out.values;
    if (!recomp_d3d_draw_constants(draw, resolved.layout, target_state, resolved.has_texture, resolved.scaled_bias,
            constants)) {
        return false;
    }
    if (recomp_d3d_draw_geometry_line(draw)) {
        // The expanded vertices are clip space already; the lines transform with the original.
        std::memcpy(out.line_transform, constants.core, 16u * sizeof(float));
        std::fill(constants.core, constants.core + 16, 0.0f);
        constants.core[0] = constants.core[5] = constants.core[10] = constants.core[15] = 1.0f;
    }
    if (lookup.consecutive) {
        last.constants_valid = true;
        last.target_state = target_state;
        last.constants_texture = resolved.has_texture;
        last.constants_bias = resolved.scaled_bias;
    }
    return true;
}

/* Draws a replayed draw's own vertex and index bytes from packet geometry:
   where an earlier pass of its packet staged them, or staged now for this pass
   and the later ones. The ring keeps small draws (they merge), interpolated
   vertices, fans and widened lines (rebuilt every pass), and what does not fit. */
void usePacketGeometry(RecompD3dPresenter *presenter, const DrawLookup &lookup,
    const RecompD3dPresenterDrawCommand &draw, SegmentDraw &queued)
{
    uint64_t *const counts = presenter->perf.counts;
    if (lookup.slot != nullptr && !presenter->replay_geometry) ++counts[kInterpolatedVertices];
    if (!lookup.cacheable || !presenter->replay_geometry || presenter->packet_geometry.failed ||
        draw.primitive_type == 7u || recomp_d3d_draw_geometry_line(draw) ||
        (queued.vertex_bytes < kPacketMinVertexBytes && queued.index_count < kPacketMinIndices)) return;
    ReplayDraw &slot = *lookup.slot;
    if (slot.geometry_serial == presenter->replay_serial && slot.vertices == draw.vertex_bytes &&
        slot.indices == draw.index_bytes) {
        ++counts[kGeometryHits];
    } else if (stagePacketGeometry(presenter, queued, slot.vertex_offset, slot.index_offset)) {
        slot.geometry_serial = presenter->replay_serial;
        slot.vertices = draw.vertex_bytes;
        slot.indices = draw.index_bytes;
    } else {
        slot.geometry_serial = 0u;
        if (!presenter->packet_geometry.failed) ++counts[kGeometryOverflows];
        return;
    }
    queued.packet = true;
    queued.packet_vertex = slot.vertex_offset;
    queued.packet_index = slot.index_offset;
}

#endif
