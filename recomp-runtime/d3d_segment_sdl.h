// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's segments: draws queued for one bound target
   (queueDraw) and recorded as one render pass (flushSegment), the vertex and
   index rings their bytes upload through, and packet geometry, which later
   passes of a replayed packet draw from without uploading again. Included
   inside its anonymous namespace after the helpers they reuse. */
#ifndef DOA2U_RECOMP_D3D_SEGMENT_SDL_H
#define DOA2U_RECOMP_D3D_SEGMENT_SDL_H

// Packet geometry's buffers; a packet's draws past them take the ring.
constexpr uint32_t kPacketVertexBytes = 16u * 1024u * 1024u, kPacketIndexBytes = 8u * 1024u * 1024u;

/* One draw for queueDraw. */
struct SegmentDraw {
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    SDL_GPUGraphicsPipeline *replay_pipeline = nullptr;  // its depth into aoReplayDepth
    bool replay_fragment = true;  // the replay fragment reads samplers and uniforms (alpha discard)
    uint8_t merge_mode = 0u;      // QueuedDraw::merge_mode
    uint32_t stride = 0u;
    const void *vertices = nullptr;
    uint32_t vertex_bytes = 0u;
    const void *indices = nullptr;  // null draws index_count sequential indices (widened lines)
    uint32_t index_count = 0u;
    const RecompD3dDrawConstants *constants = nullptr;
    const DrawBindings *bindings = nullptr;
    uint8_t stencil_ref = 0u;
    uint32_t ps_buffers = 1u;  // uniform buffers its fragment shader declares
    // Its bytes are in packet geometry at these offsets (stagePacketGeometry), not copied again.
    bool packet = false;
    uint32_t packet_vertex = 0u, packet_index = 0u;
};

uint32_t appendAligned(StagingBytes &data, const void *bytes, size_t size)
{
    const size_t at = data.size();
    const size_t offset = (at + 15u) & ~size_t{15u};
    data.resize(offset + size);
    // Zero the alignment gap so uploads stay deterministic.
    if (offset > at) std::memset(data.data() + at, 0, offset - at);
    if (size != 0u) std::memcpy(data.data() + offset, bytes, size);
    return static_cast<uint32_t>(offset);
}

bool ensureRingCapacity(RecompD3dPresenter *presenter, SDL_GPUBuffer *&buffer,
    SDL_GPUTransferBuffer *&transfer, uint32_t &capacity, uint32_t &used, uint32_t required,
    SDL_GPUBufferUsageFlags usage)
{
    if (buffer != nullptr && required <= capacity) return true;
    // The command buffer may still read the old buffer; submit it first.
    submitCommands(presenter);
    uint32_t size = std::max(capacity, usage == SDL_GPU_BUFFERUSAGE_VERTEX
        ? kInitialVertexCapacity : kInitialIndexCapacity);
    while (size < required) size *= 2u;
    if (buffer != nullptr) SDL_ReleaseGPUBuffer(presenter->device, buffer);
    if (transfer != nullptr) SDL_ReleaseGPUTransferBuffer(presenter->device, transfer);
    SDL_GPUBufferCreateInfo buffer_info{usage, size, 0};
    buffer = SDL_CreateGPUBuffer(presenter->device, &buffer_info);
    SDL_GPUTransferBufferCreateInfo transfer_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    transfer = SDL_CreateGPUTransferBuffer(presenter->device, &transfer_info);
    capacity = buffer != nullptr && transfer != nullptr ? size : 0u;
    used = 0u;
    return capacity != 0u;
}

/* Uploads one ring's segment bytes, cycling the ring when it wraps. */
bool uploadRing(RecompD3dPresenter *presenter, SDL_GPUCopyPass *pass, SDL_GPUBuffer *buffer,
    SDL_GPUTransferBuffer *transfer, uint32_t capacity, uint32_t &used, const StagingBytes &bytes,
    uint32_t &base)
{
    const uint32_t size = static_cast<uint32_t>(bytes.size());
    base = (used + 255u) & ~255u;
    // A segment of packet geometry alone uploads nothing here.
    if (size == 0u) return true;
    const bool wrap = base + size > capacity;
    if (wrap) base = 0u;
    void *mapped = SDL_MapGPUTransferBuffer(presenter->device, transfer, wrap);
    if (mapped == nullptr) return false;
    std::memcpy(static_cast<uint8_t *>(mapped) + base, bytes.data(), size);
    SDL_UnmapGPUTransferBuffer(presenter->device, transfer);
    SDL_GPUTransferBufferLocation source{transfer, base};
    SDL_GPUBufferRegion destination{buffer, base, size};
    SDL_UploadToGPUBuffer(pass, &source, &destination, wrap);
    used = base + size;
    return true;
}

/* ---- Packet geometry ------------------------------------------------------ */

void releasePacketGeometry(RecompD3dPresenter *presenter)
{
    PacketGeometry &packet = presenter->packet_geometry;
    for (SDL_GPUBuffer *buffer : {packet.vertex_buffer, packet.index_buffer}) {
        if (buffer != nullptr) SDL_ReleaseGPUBuffer(presenter->device, buffer);
    }
    for (SDL_GPUTransferBuffer *buffer : {packet.vertex_transfer, packet.index_transfer}) {
        if (buffer != nullptr) SDL_ReleaseGPUTransferBuffer(presenter->device, buffer);
    }
    packet = {};
}

/* Starts packet geometry over for the next packet. Draws still queued from the
   previous one are recorded first: the next upload cycles the buffers they read. */
void resetPacketGeometry(RecompD3dPresenter *presenter)
{
    if (std::any_of(presenter->segment.draws.begin(), presenter->segment.draws.end(),
            [](const QueuedDraw &draw) { return draw.packet; })) {
        flushSegment(presenter);
    }
    PacketGeometry &packet = presenter->packet_geometry;
    packet.vertex_data.clear();
    packet.index_data.clear();
    packet.vertex_uploaded = packet.index_uploaded = 0u;
    packet.failed = false;
}

/* Stages a draw's vertex and index bytes in packet geometry, creating its
   buffers on first use. False when they do not fit or a buffer failed. */
bool stagePacketGeometry(RecompD3dPresenter *presenter, const SegmentDraw &draw,
    uint32_t &vertex_offset, uint32_t &index_offset)
{
    PacketGeometry &packet = presenter->packet_geometry;
    if (packet.vertex_buffer == nullptr) {
        const auto buffer = [presenter](SDL_GPUBufferUsageFlags usage, uint32_t size) {
            const SDL_GPUBufferCreateInfo info{usage, size, 0};
            return SDL_CreateGPUBuffer(presenter->device, &info);
        };
        const auto transfer = [presenter](uint32_t size) {
            const SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
            return SDL_CreateGPUTransferBuffer(presenter->device, &info);
        };
        packet.vertex_buffer = buffer(SDL_GPU_BUFFERUSAGE_VERTEX, kPacketVertexBytes);
        packet.index_buffer = buffer(SDL_GPU_BUFFERUSAGE_INDEX, kPacketIndexBytes);
        packet.vertex_transfer = transfer(kPacketVertexBytes);
        packet.index_transfer = transfer(kPacketIndexBytes);
        if (packet.vertex_buffer == nullptr || packet.index_buffer == nullptr ||
            packet.vertex_transfer == nullptr || packet.index_transfer == nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: packet geometry buffers failed: %s\n", SDL_GetError());
            releasePacketGeometry(presenter);
            packet.failed = true;
            return false;
        }
    }
    const size_t index_bytes = draw.index_count * sizeof(uint16_t);
    if (((packet.vertex_data.size() + 15u) & ~size_t{15u}) + draw.vertex_bytes > kPacketVertexBytes ||
        ((packet.index_data.size() + 15u) & ~size_t{15u}) + index_bytes > kPacketIndexBytes) return false;
    vertex_offset = appendAligned(packet.vertex_data, draw.vertices, draw.vertex_bytes);
    index_offset = appendAligned(packet.index_data, draw.indices, index_bytes);
    return true;
}

/* Uploads the bytes packet geometry staged since its last upload. A packet's
   first upload cycles both buffers, which the previous packet's draws may
   still read; later ones write past what earlier passes draw from. */
bool uploadPacketBytes(SDL_GPUDevice *device, SDL_GPUCopyPass *pass, SDL_GPUBuffer *buffer,
    SDL_GPUTransferBuffer *transfer, const StagingBytes &bytes, uint32_t &uploaded)
{
    const uint32_t size = static_cast<uint32_t>(bytes.size()) - uploaded;
    if (size == 0u) return true;
    const bool cycle = uploaded == 0u;
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, cycle);
    if (mapped == nullptr) return false;
    std::memcpy(static_cast<uint8_t *>(mapped) + uploaded, bytes.data() + uploaded, size);
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_GPUTransferBufferLocation source{transfer, uploaded};
    SDL_GPUBufferRegion destination{buffer, uploaded, size};
    SDL_UploadToGPUBuffer(pass, &source, &destination, cycle);
    uploaded += size;
    return true;
}

bool uploadPacketGeometry(RecompD3dPresenter *presenter, SDL_GPUCopyPass *pass)
{
    PacketGeometry &packet = presenter->packet_geometry;
    if (uploadPacketBytes(presenter->device, pass, packet.vertex_buffer, packet.vertex_transfer,
            packet.vertex_data, packet.vertex_uploaded) &&
        uploadPacketBytes(presenter->device, pass, packet.index_buffer, packet.index_transfer,
            packet.index_data, packet.index_uploaded)) return true;
    // Its draws are dropped (flushSegment), and the ring takes the rest of the packet's.
    std::fprintf(stderr, "recomp d3d presenter: packet geometry upload failed: %s\n", SDL_GetError());
    packet.failed = true;
    packet.vertex_data.clear();
    packet.index_data.clear();
    packet.vertex_uploaded = packet.index_uploaded = 0u;
    return false;
}

/* ---- Queueing and recording ----------------------------------------------- */

void queueDraw(Segment &segment, const SegmentDraw &draw)
{
    const RecompD3dDrawConstants &constants = *draw.constants;
    const DrawBindings &bindings = *draw.bindings;
    /* Deduplicate each split constant block independently against the previous
       draw: consecutive meshes frequently share lighting or program constants
       even when their per-draw WVP or flags change. */
    std::vector<float> &uniforms = segment.uniform_data;
    const auto intern = [&](const float *src, uint32_t count, uint32_t prev_offset) -> uint32_t {
        if (prev_offset != UINT32_MAX && prev_offset + count <= uniforms.size() &&
            std::memcmp(uniforms.data() + prev_offset, src, count * sizeof(float)) == 0) {
            return prev_offset;
        }
        const uint32_t offset = static_cast<uint32_t>(uniforms.size());
        uniforms.insert(uniforms.end(), src, src + count);
        return offset;
    };
    const uint32_t prev_core = segment.draws.empty() ? UINT32_MAX : segment.draws.back().uniform_offset;
    const uint32_t prev_program = segment.draws.empty() ? UINT32_MAX : segment.draws.back().program_offset;
    const uint32_t prev_lighting = segment.draws.empty() ? UINT32_MAX : segment.draws.back().lighting_offset;
    const uint32_t prev_extra = segment.draws.empty() ? UINT32_MAX : segment.draws.back().extra_offset;
    const uint32_t uniform_offset = intern(constants.core, kCoreFloats, prev_core);
    const uint32_t program_offset = constants.has_program
        ? intern(constants.program, kProgramFloats, prev_program) : UINT32_MAX;
    const uint32_t lighting_offset = constants.has_lighting
        ? intern(constants.lighting, kLightingFloats, prev_lighting) : UINT32_MAX;
    const uint32_t extra_offset = (constants.has_extra_vs || constants.has_extra_ps)
        ? intern(constants.extra, kExtraFloats, prev_extra) : UINT32_MAX;
    // Only a fragment shader that declares the lighting buffer reads it per pixel.
    const bool pixel_lighting = constants.has_pixel_lighting && draw.ps_buffers >= 3u;
    const uint32_t stride = draw.stride, vertex_bytes = draw.vertex_bytes, index_count = draw.index_count;
    const uint32_t vertex_count = stride != 0u ? vertex_bytes / stride : 0u;
    // Packet geometry sits at its own offsets, so nothing merges into or with it.
    const uint8_t merge_mode = draw.packet ? 0u : draw.merge_mode;
    /* Merge consecutive indexed TRIANGLELIST and TRIANGLESTRIP draws with identical state by
       appending vertices directly and rebasing the new indices into the
       previous draw's span (keeps exact triangle order, big win on HUD/text). */
    if (merge_mode != 0u && stride != 0u && vertex_count * stride == vertex_bytes && !segment.draws.empty()) {
        QueuedDraw &prev = segment.draws.back();
        const bool strip = merge_mode == 2u;
        if (!prev.packet && prev.merge_mode == merge_mode && prev.pipeline == draw.pipeline &&
            prev.replay_pipeline == draw.replay_pipeline && prev.vertex_stride == stride &&
            prev.uniform_offset == uniform_offset && prev.program_offset == program_offset &&
            prev.lighting_offset == lighting_offset && prev.extra_offset == extra_offset &&
            prev.pixel_lighting == pixel_lighting &&
            prev.extra_vs == constants.has_extra_vs && prev.extra_ps == constants.has_extra_ps &&
            prev.stencil_ref == draw.stencil_ref &&
            prev.vertex_offset + prev.vertex_count * prev.vertex_stride == segment.vertex_data.size() &&
            prev.index_offset + prev.index_count * sizeof(uint16_t) == segment.index_data.size() &&
            prev.vertex_count + vertex_count <= (strip ? 65535u : 65536u) &&
            (!strip || (prev.index_count >= 3u && index_count >= 3u)) &&
            std::memcmp(prev.textures, bindings.textures, sizeof prev.textures) == 0 &&
            std::memcmp(prev.samplers, bindings.samplers, sizeof prev.samplers) == 0 &&
            std::memcmp(prev.sampler_bias, bindings.sampler_bias, sizeof prev.sampler_bias) == 0 &&
            std::memcmp(&prev.blend_constants, &bindings.blend_constants, sizeof prev.blend_constants) == 0 &&
            std::memcmp(&prev.viewport, &bindings.viewport, sizeof prev.viewport) == 0 &&
            std::memcmp(&prev.scissor, &bindings.scissor, sizeof prev.scissor) == 0) {
            const uint32_t base_vertex = prev.vertex_count;
            const auto *src_idx = static_cast<const uint16_t *>(draw.indices);
            // A strip's rebased indices stay below 0xFFFF, the strip-cut value in D3D12.
            const uint32_t index_limit = strip ? 65534u : 65535u;
            // Sequential indices end at base_vertex + vertex_count - 1, which the count check bounds.
            bool indices_fit = src_idx != nullptr || (!strip && index_count == vertex_count);
            for (uint32_t i = 0u; src_idx != nullptr && i < index_count; ++i) {
                if (static_cast<uint32_t>(src_idx[i]) + base_vertex > index_limit) {
                    indices_fit = false;
                    break;
                }
            }
            if (indices_fit) {
                const size_t v_at = segment.vertex_data.size();
                segment.vertex_data.resize(v_at + vertex_bytes);
                std::memcpy(segment.vertex_data.data() + v_at, draw.vertices, vertex_bytes);
                const size_t i_at = segment.index_data.size();
                /* Degenerate joins before a strip's indices. The strip starts at an even index of the
                   merged draw, as it does alone, so its triangles keep their winding. */
                uint16_t joins[3] = {};
                uint32_t pad = 0u;
                if (strip) {
                    uint16_t last_idx = 0u;
                    std::memcpy(&last_idx, segment.index_data.data() + i_at - sizeof last_idx, sizeof last_idx);
                    const uint16_t first_idx = static_cast<uint16_t>(src_idx[0] + base_vertex);
                    const bool odd = (prev.index_count & 1u) != 0u;
                    pad = odd ? 3u : 2u;
                    joins[0] = last_idx;
                    joins[1] = odd ? last_idx : first_idx;
                    joins[2] = first_idx;
                }
                segment.index_data.resize(i_at + (pad + index_count) * sizeof(uint16_t));
                auto *dst_idx = reinterpret_cast<uint16_t *>(segment.index_data.data() + i_at);
                for (uint32_t i = 0u; i < pad; ++i) dst_idx[i] = joins[i];
                for (uint32_t i = 0u; i < index_count; ++i) {
                    dst_idx[pad + i] = static_cast<uint16_t>((src_idx != nullptr ? src_idx[i] : i) + base_vertex);
                }
                prev.vertex_count += vertex_count;
                prev.index_count += pad + index_count;
                return;
            }
        }
    }
    QueuedDraw queued;
    queued.pipeline = draw.pipeline;
    queued.replay_pipeline = draw.replay_pipeline;
    queued.replay_fragment = draw.replay_fragment;
    if (draw.packet) {
        queued.packet = true;
        queued.vertex_offset = draw.packet_vertex;
        queued.index_offset = draw.packet_index;
    } else {
        queued.vertex_offset = appendAligned(segment.vertex_data, draw.vertices, vertex_bytes);
        queued.index_offset = appendAligned(segment.index_data, draw.indices,
            draw.indices != nullptr ? index_count * sizeof(uint16_t) : 0u);
        if (draw.indices == nullptr) {
            segment.index_data.resize(queued.index_offset + index_count * sizeof(uint16_t));
            auto *dst_idx = reinterpret_cast<uint16_t *>(segment.index_data.data() + queued.index_offset);
            for (uint32_t i = 0u; i < index_count; ++i) dst_idx[i] = static_cast<uint16_t>(i);
        }
    }
    queued.vertex_count = vertex_count;
    queued.vertex_stride = stride;
    queued.index_count = index_count;
    queued.uniform_offset = uniform_offset;
    queued.program_offset = program_offset;
    queued.lighting_offset = lighting_offset;
    queued.extra_offset = extra_offset;
    queued.pixel_lighting = pixel_lighting;
    queued.extra_vs = constants.has_extra_vs;
    queued.extra_ps = constants.has_extra_ps;
    std::copy(std::begin(bindings.textures), std::end(bindings.textures), queued.textures);
    std::copy(std::begin(bindings.samplers), std::end(bindings.samplers), queued.samplers);
    std::copy(std::begin(bindings.sampler_bias), std::end(bindings.sampler_bias), queued.sampler_bias);
    queued.blend_constants = bindings.blend_constants;
    queued.stencil_ref = draw.stencil_ref;
    queued.merge_mode = merge_mode;
    queued.viewport = bindings.viewport;
    queued.scissor = bindings.scissor;
    segment.draws.push_back(queued);
}

/* Uploads the segment's ring bytes, and what packet geometry staged since its
   last upload, ahead of the render pass that draws them. */
bool uploadSegment(RecompD3dPresenter *presenter, Segment &segment, SDL_GPUCommandBuffer *&commands,
    uint32_t &vertex_base, uint32_t &index_base)
{
    PerfTimer timer(presenter->perf, kCopyNs);
    if (!ensureRingCapacity(presenter, presenter->vertex_buffer, presenter->vertex_transfer,
            presenter->vertex_capacity, presenter->vertex_used,
            static_cast<uint32_t>(segment.vertex_data.size()), SDL_GPU_BUFFERUSAGE_VERTEX) ||
        !ensureRingCapacity(presenter, presenter->index_buffer, presenter->index_transfer,
            presenter->index_capacity, presenter->index_used,
            static_cast<uint32_t>(segment.index_data.size()), SDL_GPU_BUFFERUSAGE_INDEX)) return false;
    commands = commandBuffer(presenter);
    SDL_GPUCopyPass *copy = commands != nullptr ? SDL_BeginGPUCopyPass(commands) : nullptr;
    if (copy == nullptr) return false;
    const bool ready = uploadRing(presenter, copy, presenter->vertex_buffer, presenter->vertex_transfer,
            presenter->vertex_capacity, presenter->vertex_used, segment.vertex_data, vertex_base) &&
        uploadRing(presenter, copy, presenter->index_buffer, presenter->index_transfer,
            presenter->index_capacity, presenter->index_used, segment.index_data, index_base);
    // A packet geometry failure marks it failed; record() then skips only its draws.
    if (ready) (void)uploadPacketGeometry(presenter, copy);
    SDL_EndGPUCopyPass(copy);
    return ready;
}

/* Begins the segment's render pass, taking the pending clears of its targets. */
SDL_GPURenderPass *beginSegmentPass(RecompD3dPresenter *presenter, const Segment &segment,
    SDL_GPUCommandBuffer *commands)
{
    SDL_GPUColorTargetInfo color[2]{};
    color[0].texture = segment.color;
    color[1].texture = segment.depth_copy;
    for (SDL_GPUColorTargetInfo &target : color) {
        SDL_FColor pending{};
        if (takeColorClear(presenter, target.texture, pending)) {
            target.load_op = SDL_GPU_LOADOP_CLEAR;
            target.clear_color = pending;
        } else {
            target.load_op = SDL_GPU_LOADOP_LOAD;
        }
        target.store_op = SDL_GPU_STOREOP_STORE;
    }
    SDL_GPUDepthStencilTargetInfo depth{};
    depth.texture = segment.depth;
    RecompD3dPresenter::PendingDepthClear pending_depth{};
    if (takeDepthClear(presenter, segment.depth, pending_depth)) {
        depth.load_op = pending_depth.clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.clear_depth = pending_depth.z;
        depth.stencil_load_op = pending_depth.clear_stencil ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.clear_stencil = pending_depth.stencil;
    } else {
        depth.load_op = SDL_GPU_LOADOP_LOAD;
        depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
    }
    depth.store_op = SDL_GPU_STOREOP_STORE;
    depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    return SDL_BeginGPURenderPass(commands, color, segment.depth_copy != nullptr ? 2u : 1u,
        segment.depth != nullptr ? &depth : nullptr);
}

void flushSegment(RecompD3dPresenter *presenter, Segment &segment)
{
    if (segment.draws.empty()) {
        if (presenter->segment.draws.empty() && presenter->count_segment.draws.empty())
            releaseRetiredResources(presenter);
        return;
    }
    PerfTimer flush_timer(presenter->perf, kFlushNs);
    uint64_t *const counts = presenter->perf.counts;
    ++counts[kSegments];
    counts[kQueuedDraws] += segment.draws.size();
    counts[kGeometryBytes] += segment.vertex_data.size() + segment.index_data.size();
    SDL_GPUCommandBuffer *commands = nullptr;
    uint32_t vertex_base = 0u, index_base = 0u;
    SDL_GPURenderPass *pass = uploadSegment(presenter, segment, commands, vertex_base, index_base)
        ? beginSegmentPass(presenter, segment, commands) : nullptr;
    const PacketGeometry &packet = presenter->packet_geometry;
    /* What record draws: the segment's draws as queued or, for ambient
       occlusion's replay, those that write its depth, depth only and scaled
       onto ao_replay_depth. */
    struct RecordPass {
        SDL_GPUGraphicsPipeline *QueuedDraw::*pipeline;
        bool color;      // sets blend constants, the stencil reference and per-pixel lighting
        float sx, sy;    // viewport scale onto the target
        int width, height;  // the scaled scissor's bounds, or 0 to keep each draw's own
    };
    const auto record = [&](SDL_GPURenderPass *render, const RecordPass &config) {
        SDL_GPUGraphicsPipeline *pipeline = nullptr;
        uint32_t uniforms = UINT32_MAX, program = UINT32_MAX;
        const float *fragment_core = nullptr;  // the core block the fragment stage last received
        uint32_t lighting_vs = UINT32_MAX, lighting_ps = UINT32_MAX;
        uint32_t extra_vs = UINT32_MAX, extra_ps = UINT32_MAX;
        SDL_GPUTextureSamplerBinding bound[4]{};
        SDL_FColor constants{-1.0f, -1.0f, -1.0f, -1.0f};
        float sampler_bias[4] = {NAN, NAN, NAN, NAN};
        const bool push_bias = presenter->shader_target == RecompShaderTarget::Msl;
        int stencil = -1;
        SDL_GPUViewport viewport{};
        SDL_Rect scissor{-1, -1, -1, -1};
        SDL_GPUBuffer *vertex_buffer = nullptr, *index_buffer = nullptr;
        uint32_t vertex_offset = UINT32_MAX;
        for (const QueuedDraw &draw : segment.draws) {
            SDL_GPUGraphicsPipeline *const next = draw.*config.pipeline;
            if (next == nullptr || (draw.packet && packet.failed)) continue;
            SDL_GPUViewport draw_viewport = draw.viewport;
            SDL_Rect draw_scissor = draw.scissor;
            if (config.width != 0) {
                const float sx = config.sx, sy = config.sy;
                draw_viewport = {draw.viewport.x * sx, draw.viewport.y * sy, draw.viewport.w * sx,
                    draw.viewport.h * sy, draw.viewport.min_depth, draw.viewport.max_depth};
                // A scaled texel is covered when its centre, in main pixels, is inside the scissor.
                const auto edge = [](int at, float scale, int size) {
                    return std::clamp(static_cast<int>(std::ceil(at * scale - 0.5f)), 0, size);
                };
                const int left = edge(draw.scissor.x, sx, config.width);
                const int top = edge(draw.scissor.y, sy, config.height);
                const int right = edge(draw.scissor.x + draw.scissor.w, sx, config.width);
                const int bottom = edge(draw.scissor.y + draw.scissor.h, sy, config.height);
                if (right <= left || bottom <= top) continue;
                draw_scissor = {left, top, right - left, bottom - top};
            }
            if (next != pipeline) {
                SDL_BindGPUGraphicsPipeline(render, next);
                pipeline = next;
            }
            // Packet draws read packet geometry at their own offsets; the rest read this segment's upload.
            SDL_GPUBuffer *const draw_vertices = draw.packet ? packet.vertex_buffer : presenter->vertex_buffer;
            const uint32_t draw_vertex = draw.packet ? draw.vertex_offset : vertex_base + draw.vertex_offset;
            if (draw_vertices != vertex_buffer || draw_vertex != vertex_offset) {
                vertex_buffer = draw_vertices;
                vertex_offset = draw_vertex;
                const SDL_GPUBufferBinding binding{vertex_buffer, vertex_offset};
                SDL_BindGPUVertexBuffers(render, 0u, &binding, 1u);
            }
            // Draws select their indices with first_index, so each index buffer binds once.
            SDL_GPUBuffer *const draw_indices = draw.packet ? packet.index_buffer : presenter->index_buffer;
            if (draw_indices != index_buffer) {
                index_buffer = draw_indices;
                const SDL_GPUBufferBinding binding{index_buffer, 0u};
                SDL_BindGPUIndexBuffer(render, &binding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            }
            // An opaque replay draw's empty fragment takes no samplers or uniforms.
            const bool fragment_resources = config.color || draw.replay_fragment;
            if (draw.uniform_offset != uniforms) {
                uniforms = draw.uniform_offset;
                SDL_PushGPUVertexUniformData(commands, 0u, segment.uniform_data.data() + uniforms,
                    kCoreFloats * sizeof(float));
                ++counts[kVertexPushes];
            }
            // Consecutive draws often differ only in the vertex-only matrices ahead of the fragment's floats.
            const float *core = segment.uniform_data.data() + draw.uniform_offset;
            if (fragment_resources && core != fragment_core && (fragment_core == nullptr ||
                    std::memcmp(core + kRecompD3dDrawFragmentCoreOffset, fragment_core + kRecompD3dDrawFragmentCoreOffset,
                        (kCoreFloats - kRecompD3dDrawFragmentCoreOffset) * sizeof(float)) != 0)) {
                fragment_core = core;
                SDL_PushGPUFragmentUniformData(commands, 0u, core, kCoreFloats * sizeof(float));
                ++counts[kFragmentPushes];
            }
            if (draw.program_offset != UINT32_MAX && draw.program_offset != program) {
                program = draw.program_offset;
                SDL_PushGPUVertexUniformData(commands, 1u, segment.uniform_data.data() + program,
                    kProgramFloats * sizeof(float));
                ++counts[kVertexPushes];
            }
            if (draw.lighting_offset != UINT32_MAX) {
                if (draw.lighting_offset != lighting_vs) {
                    lighting_vs = draw.lighting_offset;
                    SDL_PushGPUVertexUniformData(commands, 2u, segment.uniform_data.data() + lighting_vs,
                        kLightingFloats * sizeof(float));
                    ++counts[kVertexPushes];
                }
                if (config.color && draw.pixel_lighting && draw.lighting_offset != lighting_ps) {
                    lighting_ps = draw.lighting_offset;
                    SDL_PushGPUFragmentUniformData(commands, 2u, segment.uniform_data.data() + lighting_ps,
                        kLightingFloats * sizeof(float));
                    ++counts[kFragmentPushes];
                }
            }
            if (draw.extra_offset != UINT32_MAX) {
                if (draw.extra_vs && draw.extra_offset != extra_vs) {
                    extra_vs = draw.extra_offset;
                    SDL_PushGPUVertexUniformData(commands, 3u, segment.uniform_data.data() + extra_vs,
                        kExtraFloats * sizeof(float));
                    ++counts[kVertexPushes];
                }
                if (draw.extra_ps && fragment_resources && draw.extra_offset != extra_ps) {
                    extra_ps = draw.extra_offset;
                    SDL_PushGPUFragmentUniformData(commands, 3u, segment.uniform_data.data() + extra_ps,
                        kExtraFloats * sizeof(float));
                    ++counts[kFragmentPushes];
                }
            }
            bool rebind = false;
            for (unsigned slot = 0u; fragment_resources && slot < 4u; ++slot) {
                rebind |= bound[slot].texture != draw.textures[slot] || bound[slot].sampler != draw.samplers[slot];
                bound[slot] = {draw.textures[slot], draw.samplers[slot]};
            }
            if (rebind) {
                SDL_BindGPUFragmentSamplers(render, 0u, bound, 4u);
                ++counts[kSamplerBinds];
            }
            if (fragment_resources && push_bias &&
                std::memcmp(draw.sampler_bias, sampler_bias, sizeof sampler_bias) != 0) {
                std::memcpy(sampler_bias, draw.sampler_bias, sizeof sampler_bias);
                SDL_PushGPUFragmentUniformData(commands, 1u, sampler_bias, sizeof sampler_bias);
            }
            if (config.color && std::memcmp(&draw.blend_constants, &constants, sizeof constants) != 0) {
                constants = draw.blend_constants;
                SDL_SetGPUBlendConstants(render, constants);
            }
            if (config.color && draw.stencil_ref != stencil) {
                stencil = draw.stencil_ref;
                SDL_SetGPUStencilReference(render, draw.stencil_ref);
            }
            if (std::memcmp(&draw_viewport, &viewport, sizeof viewport) != 0) {
                viewport = draw_viewport;
                SDL_SetGPUViewport(render, &viewport);
            }
            if (std::memcmp(&draw_scissor, &scissor, sizeof scissor) != 0) {
                scissor = draw_scissor;
                SDL_SetGPUScissor(render, &scissor);
            }
            // appendAligned keeps index offsets 16-byte aligned, and merges extend the same span.
            const uint32_t draw_index = draw.packet ? draw.index_offset : index_base + draw.index_offset;
            SDL_DrawGPUIndexedPrimitives(render, draw.index_count, 1u,
                draw_index / static_cast<uint32_t>(sizeof(uint16_t)), 0, 0u);
            if (!config.color) ++counts[kAoDraws];
        }
    };
    if (pass != nullptr) {
        {
            PerfTimer timer(presenter->perf, kMainPassNs);
            record(pass, {&QueuedDraw::pipeline, true, 1.0f, 1.0f, 0, 0});
            SDL_EndGPURenderPass(pass);
        }
        if (segment.replay_depth != nullptr && std::any_of(segment.draws.begin(), segment.draws.end(),
                [](const QueuedDraw &draw) { return draw.replay_pipeline != nullptr; })) {
            PerfTimer timer(presenter->perf, kAoReplayNs);
            SDL_GPUDepthStencilTargetInfo replay{};
            replay.texture = segment.replay_depth;
            RecompD3dPresenter::PendingDepthClear clear{};
            replay.load_op = takeDepthClear(presenter, segment.replay_depth, clear) && clear.clear_depth
                ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            replay.clear_depth = clear.z;
            replay.store_op = SDL_GPU_STOREOP_STORE;
            replay.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
            replay.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            uint32_t width = 0u, height = 0u;
            recomp_ao_target_size(mainWidth(presenter), mainHeight(presenter), width, height);
            const RecordPass depth_only{&QueuedDraw::replay_pipeline, false,
                static_cast<float>(width) / mainWidth(presenter), static_cast<float>(height) / mainHeight(presenter),
                static_cast<int>(width), static_cast<int>(height)};
            if (SDL_GPURenderPass *depth_pass = SDL_BeginGPURenderPass(commands, nullptr, 0u, &replay)) {
                record(depth_pass, depth_only);
                SDL_EndGPURenderPass(depth_pass);
            }
        }
    } else {
        std::fprintf(stderr, "recomp d3d presenter: dropped %zu draws: %s\n",
            segment.draws.size(), SDL_GetError());
    }
    segment.draws.clear();
    segment.vertex_data.clear();
    segment.index_data.clear();
    segment.uniform_data.clear();
    if (presenter->segment.draws.empty() && presenter->count_segment.draws.empty())
        releaseRetiredResources(presenter);
}

void flushSegment(RecompD3dPresenter *presenter)
{
    flushSegment(presenter, presenter->segment);
}

void flushAllSegments(RecompD3dPresenter *presenter)
{
    flushSegment(presenter, presenter->segment);
    flushSegment(presenter, presenter->count_segment);
}

#endif
