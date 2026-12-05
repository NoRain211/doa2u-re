// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp.h"
#include "d3d_draw_model.h"
#include "d3d_presenter_common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

std::atomic<uint32_t> runtime_fps{0u};
std::atomic<uint32_t> measured_output_fps{0u};

RecompInterpSettings settingsForFps(uint32_t fps)
{
    RecompInterpSettings settings{};
    if (fps <= 60u) return settings;
    const uint32_t clamped = (std::min)(fps, kRecompInterpMaxSubframes * 60u);
    const uint32_t subframes = (std::max)(2u, (std::min)(kRecompInterpMaxSubframes, (clamped + 30u) / 60u));
    settings.subframes = subframes;
    settings.target_fps = subframes * 60u;
    return settings;
}

constexpr uint64_t kFnvBasis = 0xcbf29ce484222325ull;

uint64_t fnvMix(uint64_t hash, uint64_t value)
{
    for (int i = 0; i < 8; ++i) {
        hash = (hash ^ ((value >> (i * 8)) & 0xffu)) * 0x100000001b3ull;
    }
    return hash;
}

// Remembers the last key's lookup: consecutive draws usually share a key.
template <class V>
struct LastKeyMemo {
    bool valid = false;
    uint64_t key = 0u;
    V *value = nullptr;

    template <class Lookup>
    V *get(uint64_t k, Lookup &&lookup)
    {
        if (!valid || key != k) {
            value = lookup(k);
            key = k;
            valid = true;
        }
        return value;
    }
};

uint32_t logicalTargetId(const RecompD3dPresenterDrawCommand &draw)
{
    // Main backbuffer double-buffers across two Xbox addresses; only offscreen targets distinguish by address.
    return draw.target.offscreen ? draw.target.color.data : 0u;
}

bool eligible3dDraw(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.program_count == 0u && draw.has_transform && draw.has_interp_transforms &&
        draw.blend_weight_count <= 3u && draw.vertex_count > 0u && draw.vertex_stride > 0u;
}

bool eligibleProgramDraw(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.program != nullptr && draw.program_count > 0u &&
        draw.program_count <= RECOMP_D3D_BOOT_PROGRAM_TOKENS &&
        draw.vertex_count > 0u && draw.vertex_stride > 0u;
}

bool eligibleUiDraw(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.program_count == 0u && !draw.has_transform &&
        (draw.fvf & 0x0eu) == 4u && !draw.target.offscreen &&
        !draw.texture.render_target && !draw.texture_is_backbuffer && !draw.texture_is_front_buffer &&
        !draw.four_tap_filter && !draw.bright_pass && !draw.luminance_tint && !draw.distortion &&
        (draw.primitive_type == 5u || draw.primitive_type == 6u || draw.primitive_type == 7u) &&
        draw.vertex_count >= 3u && draw.vertex_count <= 64u &&
        draw.vertex_stride >= 16u && draw.vertex_bytes != nullptr;
}

size_t vertexBytes(const RecompD3dPresenterDrawCommand &draw)
{
    return static_cast<size_t>(draw.vertex_count) * draw.vertex_stride;
}

} // namespace

RecompInterpSettings recomp_interp_parse_fps(const char *value)
{
    RecompInterpSettings settings{};
    if (value == nullptr || value[0] == '\0') return settings;
    char *end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed <= 60l) return settings;
    return settingsForFps(static_cast<uint32_t>((std::min)(parsed, 240l)));
}

RecompInterpSettings recomp_interp_current()
{
    const uint32_t override_fps = runtime_fps.load(std::memory_order_relaxed);
    return override_fps != 0u ? settingsForFps(override_fps) : recomp_interp_parse_fps(std::getenv("RECOMP_D3D_FPS"));
}

void recomp_interp_publish_output_fps(uint32_t fps)
{
    measured_output_fps.store(fps, std::memory_order_relaxed);
}

extern "C" void recomp_d3d_presenter_set_fps(uint32_t fps)
{
    if (fps == 0u) {
        runtime_fps.store(0u, std::memory_order_relaxed);
        return;
    }
    const uint32_t target = settingsForFps(fps).target_fps;
    runtime_fps.store(target, std::memory_order_relaxed);
    if (target <= 60u) measured_output_fps.store(0u, std::memory_order_relaxed);
}

extern "C" uint32_t recomp_d3d_presenter_output_fps(void)
{
    return measured_output_fps.load(std::memory_order_relaxed);
}

void D3dFrameInterpolator::Telemetry::tickAndLog()
{
    static const bool log = [] {
        const char *v = std::getenv("RECOMP_D3D_INTERP_LOG");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    if (++frames < 60u) return;
    if (log) {
        std::fprintf(stderr,
            "recomp d3d interp: 3d=%u match=%u cam_cut=%u world_cut=%u no_cam=%u "
            "vert=%u/%u(cut=%u) prog=%u match=%u ok=%u cut=%u ui=%u match=%u moved=%u cut=%u other=%u\n",
            fixed_total, fixed_matched, fixed_cam_cut, fixed_world_cut, fixed_no_cam,
            fixed_vert_ok, fixed_vert_try, fixed_vert_cut,
            prog_total, prog_matched, prog_ok, prog_cut,
            ui_total, ui_matched, ui_moved, ui_cut, ineligible_draws);
    }
    *this = {};
}

uint64_t D3dFrameInterpolator::drawKey(const RecompD3dPresenterDrawCommand &draw)
{
    uint64_t h = kFnvBasis;
    h = fnvMix(h, logicalTargetId(draw));
    h = fnvMix(h, draw.target.offscreen ? 1u : 0u);
    h = fnvMix(h, draw.interp_source.vertex_address);
    h = fnvMix(h, draw.interp_source.index_address);
    h = fnvMix(h, draw.has_texture ? draw.texture.data : 0u);
    h = fnvMix(h, draw.fvf);
    h = fnvMix(h, draw.primitive_type);
    h = fnvMix(h, draw.vertex_count);
    h = fnvMix(h, draw.index_count);
    h = fnvMix(h, draw.vertex_stride);
    h = fnvMix(h, draw.blend_weight_count);
    h = fnvMix(h, draw.program_count);
    return h;
}

uint64_t D3dFrameInterpolator::uiSpriteKey(const RecompD3dPresenterDrawCommand &draw, uint64_t index_hash)
{
    uint64_t h = kFnvBasis;
    h = fnvMix(h, 0x32445549ull); // domain tag distinct from 3D keys
    h = fnvMix(h, logicalTargetId(draw));
    h = fnvMix(h, draw.has_texture ? draw.texture.data : 0u);
    h = fnvMix(h, draw.fvf);
    h = fnvMix(h, draw.primitive_type);
    h = fnvMix(h, draw.vertex_count);
    h = fnvMix(h, draw.index_count);
    h = fnvMix(h, draw.vertex_stride);
    h = fnvMix(h, index_hash);

    RecompD3dVertexLayout layout{};
    if (draw.vertex_bytes != nullptr && recomp_d3d_fvf_layout(draw.fvf, &layout)) {
        const auto *bytes = static_cast<const uint8_t *>(draw.vertex_bytes);
        if (draw.has_texture && layout.texcoord_count > 0u &&
            layout.texcoord_offset + 8u <= draw.vertex_stride) {
            for (uint32_t i = 0u; i < draw.vertex_count; ++i) {
                float uv[2];
                std::memcpy(uv, bytes + static_cast<size_t>(i) * draw.vertex_stride + layout.texcoord_offset, sizeof uv);
                if (uv[0] == 0.0f) uv[0] = 0.0f;
                if (uv[1] == 0.0f) uv[1] = 0.0f;
                uint64_t bits = 0u;
                std::memcpy(&bits, uv, sizeof bits);
                h = fnvMix(h, bits);
            }
        } else if (!draw.has_texture && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT &&
                   layout.diffuse_offset + 4u <= draw.vertex_stride) {
            for (uint32_t i = 0u; i < draw.vertex_count; ++i) {
                uint32_t color = 0u;
                std::memcpy(&color, bytes + static_cast<size_t>(i) * draw.vertex_stride + layout.diffuse_offset, sizeof color);
                h = fnvMix(h, color);
            }
        }
    }
    return h == 0u ? 1u : h;
}

bool D3dFrameInterpolator::uiCentroid(const RecompD3dPresenterDrawCommand &draw, float out[2])
{
    RecompD3dVertexLayout layout{};
    if (draw.vertex_bytes == nullptr || draw.vertex_count == 0u ||
        !recomp_d3d_fvf_layout(draw.fvf, &layout) || !layout.pretransformed ||
        layout.position_offset + 8u > draw.vertex_stride) {
        return false;
    }
    const auto *bytes = static_cast<const uint8_t *>(draw.vertex_bytes);
    double sx = 0.0, sy = 0.0;
    for (uint32_t i = 0u; i < draw.vertex_count; ++i) {
        float xy[2];
        std::memcpy(xy, bytes + static_cast<size_t>(i) * draw.vertex_stride + layout.position_offset, sizeof xy);
        if (!std::isfinite(xy[0]) || !std::isfinite(xy[1])) return false;
        sx += xy[0];
        sy += xy[1];
    }
    out[0] = static_cast<float>(sx / static_cast<double>(draw.vertex_count));
    out[1] = static_cast<float>(sy / static_cast<double>(draw.vertex_count));
    return true;
}

uint64_t D3dFrameInterpolator::cameraKey(const RecompD3dPresenterDrawCommand &draw)
{
    uint64_t h = kFnvBasis;
    h = fnvMix(h, logicalTargetId(draw));
    h = fnvMix(h, draw.target.offscreen ? 1u : 0u);
    for (int i = 0; i < 4; ++i) {
        h = fnvMix(h, static_cast<uint64_t>(static_cast<int32_t>(std::lround(draw.viewport[i]))));
    }
    return h;
}

bool D3dFrameInterpolator::classify(const RecompD3dPresenterDrawCommand &draw, MatchInfo &match)
{
    if (eligible3dDraw(draw)) {
        match.kind = DrawKind::FIXED_3D;
    } else if (eligibleProgramDraw(draw)) {
        match.program_layout = recomp_interp_classify_program(draw);
        if (match.program_layout.kind == RecompInterpProgramKind::NONE) return false;
        match.kind = DrawKind::PROGRAM_3D;
    } else if (eligibleUiDraw(draw)) {
        match.kind = DrawKind::UI_2D;
    } else {
        return false;
    }
    match.index_hash = recompD3dTextureFingerprint(draw.index_bytes,
        static_cast<size_t>(draw.index_count) * sizeof(uint16_t));
    if (draw.vertex_bytes != nullptr && vertexBytes(draw) != 0u) {
        match.vertex_hash = recompD3dTextureFingerprint(draw.vertex_bytes, vertexBytes(draw));
    }
    if (match.kind == DrawKind::UI_2D) {
        // An eligible sprite without a finite centroid stays unmatched and uncommitted.
        if (uiCentroid(draw, match.centroid)) match.key = uiSpriteKey(draw, match.index_hash);
        else match.kind = DrawKind::NONE;
    } else {
        match.key = drawKey(draw);
        match.camera_key = cameraKey(draw);
    }
    return true;
}

void D3dFrameInterpolator::reset()
{
    has_previous_ = false;
    prepared_ = false;
    cam_cache_.populated = false;
    transform_cache_.valid = false;
    prev_draws_.clear();
    prev_programs_.clear();
    prev_vertices_.clear();
    prev_by_key_.clear();
    prev_cameras_.clear();
    prev_used_.clear();
    matches_.clear();
}

bool D3dFrameInterpolator::interpCameraCached(const float prev_view[16], const float prev_proj[16],
    const float curr_view[16], const float curr_proj[16], float alpha,
    float out_view[16], float out_proj[16], float out_vp[16])
{
    if (cam_cache_.populated && cam_cache_.alpha == alpha &&
        std::memcmp(cam_cache_.prev_view, prev_view, 64u) == 0 &&
        std::memcmp(cam_cache_.curr_view, curr_view, 64u) == 0 &&
        std::memcmp(cam_cache_.prev_proj, prev_proj, 64u) == 0 &&
        std::memcmp(cam_cache_.curr_proj, curr_proj, 64u) == 0) {
        if (cam_cache_.ok) {
            std::memcpy(out_view, cam_cache_.view_interp, 64u);
            std::memcpy(out_proj, cam_cache_.proj_interp, 64u);
            std::memcpy(out_vp, cam_cache_.vp_interp, 64u);
        }
        return cam_cache_.ok;
    }
    cam_cache_.populated = true;
    cam_cache_.alpha = alpha;
    std::memcpy(cam_cache_.prev_view, prev_view, 64u);
    std::memcpy(cam_cache_.prev_proj, prev_proj, 64u);
    std::memcpy(cam_cache_.curr_view, curr_view, 64u);
    std::memcpy(cam_cache_.curr_proj, curr_proj, 64u);
    cam_cache_.ok = recomp_interp_camera(prev_view, prev_proj, curr_view, curr_proj, alpha,
        cam_cache_.view_interp, cam_cache_.proj_interp);
    if (cam_cache_.ok) {
        recomp_interp_mul4(cam_cache_.view_interp, cam_cache_.proj_interp, cam_cache_.vp_interp);
        std::memcpy(out_view, cam_cache_.view_interp, 64u);
        std::memcpy(out_proj, cam_cache_.proj_interp, 64u);
        std::memcpy(out_vp, cam_cache_.vp_interp, 64u);
    }
    return cam_cache_.ok;
}

size_t D3dFrameInterpolator::findPrevious(const RecompD3dPresenterDrawCommand &draw,
    const MatchInfo &match, const KeyBucket &bucket) const
{
    size_t best = SIZE_MAX;
    float best_dist2 = 1.0e30f;
    const uint32_t target_id = logicalTargetId(draw);
    for (size_t idx = bucket.head; idx != SIZE_MAX; idx = prev_draws_[idx].next_same_key) {
        if (prev_used_[idx] != 0u) continue;
        const PrevDraw &cand = prev_draws_[idx];
        if (cand.kind != match.kind || cand.target_data != target_id || cand.fvf != draw.fvf ||
            cand.primitive_type != draw.primitive_type || cand.vertex_count != draw.vertex_count ||
            cand.vertex_stride != draw.vertex_stride || cand.index_count != draw.index_count ||
            cand.blend_weight_count != draw.blend_weight_count || cand.program_count != draw.program_count) {
            continue;
        }
        float dist2 = 0.0f;
        if (match.kind == DrawKind::FIXED_3D) {
            const float dx = draw.interp_world[0][12] - cand.world[0][12];
            const float dy = draw.interp_world[0][13] - cand.world[0][13];
            const float dz = draw.interp_world[0][14] - cand.world[0][14];
            dist2 = dx * dx + dy * dy + dz * dz;
        } else if (match.kind == DrawKind::UI_2D) {
            const float dx = match.centroid[0] - cand.centroid[0];
            const float dy = match.centroid[1] - cand.centroid[1];
            dist2 = dx * dx + dy * dy;
            if (dist2 > kRecompInterpMaxUiJumpPx * kRecompInterpMaxUiJumpPx) continue;
        } else if (cand.program_snapshot != SIZE_MAX) {
            const float (*pc)[4] = prev_programs_[cand.program_snapshot].c;
            const unsigned pos_slot =
                match.program_layout.kind == RecompInterpProgramKind::WORLD_100_VP_96 ? 100u : 96u;
            const float dx = draw.program->constants[pos_slot][3] - pc[pos_slot - 96u][3];
            const float dy = draw.program->constants[pos_slot + 1u][3] - pc[pos_slot - 96u + 1u][3];
            const float dz = draw.program->constants[pos_slot + 2u][3] - pc[pos_slot - 96u + 2u][3];
            dist2 = dx * dx + dy * dy + dz * dz;
        }
        if (best == SIZE_MAX || dist2 < best_dist2) {
            best = idx;
            best_dist2 = dist2;
        }
    }
    return best;
}

void D3dFrameInterpolator::prepare(const D3dCapturePacket &curr_packet)
{
    prepared_ = true;
    cam_cache_.populated = false;
    transform_cache_.valid = false;
    matches_.assign(curr_packet.count(), MatchInfo{});
    if (has_previous_) {
        telemetry_.tickAndLog();
        prev_used_.assign(prev_draws_.size(), 0u);
    }
    LastKeyMemo<const KeyBucket> buckets;
    LastKeyMemo<const PrevCamera> cameras;
    const auto findBucket = [this](uint64_t key) -> const KeyBucket * {
        const auto found = prev_by_key_.find(key);
        return found != prev_by_key_.end() ? &found->second : nullptr;
    };
    const auto findCamera = [this](uint64_t key) -> const PrevCamera * {
        const auto found = prev_cameras_.find(key);
        return found != prev_cameras_.end() && found->second.valid ? &found->second : nullptr;
    };

    for (size_t i = 0u; i < curr_packet.count(); ++i) {
        if (curr_packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
        const auto &command = curr_packet.command(i);
        if (command.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW) continue;
        const auto &draw = command.data.draw;
        MatchInfo &match = matches_[i];
        const bool eligible = classify(draw, match);
        if (!has_previous_) continue;
        if (!eligible) {
            ++telemetry_.ineligible_draws;
            continue;
        }
        if (match.kind == DrawKind::NONE) continue;

        const KeyBucket *bucket = buckets.get(match.key, findBucket);
        const size_t best = bucket != nullptr && bucket->count <= kMaxBucketMatch
            ? findPrevious(draw, match, *bucket) : SIZE_MAX;
        const PrevDraw *prev = best != SIZE_MAX ? &prev_draws_[best] : nullptr;
        if (match.kind != DrawKind::UI_2D && (prev == nullptr || !prev->has_interp_transforms)) {
            match.fallback_camera = cameras.get(match.camera_key, findCamera);
        }
        if (prev == nullptr) continue;
        prev_used_[best] = 1u;
        match.prev_index = best;

        const size_t vb_len = vertexBytes(draw);
        if (draw.vertex_bytes == nullptr || vb_len == 0u || prev->index_hash != match.index_hash) continue;
        const bool same_len = prev->vertex_bytes_len == vb_len;
        const auto bytesDiffer = [&] {
            return std::memcmp(prev_vertices_.data() + prev->vertex_offset, draw.vertex_bytes, vb_len) != 0;
        };
        if (match.kind == DrawKind::UI_2D) {
            match.interpolate_vertices = same_len && bytesDiffer();
        } else {
            const bool changed = match.vertex_hash != prev->vertex_hash ||
                (vb_len <= 1024u && same_len && bytesDiffer());
            match.mark_dynamic_vb = changed || prev->dynamic_vb;
            match.interpolate_vertices = changed && same_len;
        }
    }
}

bool D3dFrameInterpolator::interpolateUi2d(const MatchInfo &match, const PrevDraw *prev,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    ++telemetry_.ui_total;
    if (prev != nullptr) ++telemetry_.ui_matched;
    if (prev == nullptr || !match.interpolate_vertices || curr.vertex_bytes == nullptr) return false;
    vertex_scratch_.resize(vertexBytes(curr));
    if (!recomp_interp_ui_vertices(prev_vertices_.data() + prev->vertex_offset,
            curr.vertex_bytes, curr.fvf, curr.vertex_count, curr.vertex_stride,
            alpha, kRecompInterpMaxUiJumpPx, vertex_scratch_.data())) {
        ++telemetry_.ui_cut;
        return false;
    }
    recompD3dCopyDrawCommandForSubmit(out, curr);
    out.vertex_bytes = vertex_scratch_.data();
    ++telemetry_.ui_moved;
    return true;
}

bool D3dFrameInterpolator::interpolateProgram3d(const MatchInfo &match, const PrevDraw *prev,
    const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    ++telemetry_.prog_total;
    if (prev != nullptr) ++telemetry_.prog_matched;
    if (curr.program == nullptr) return false;
    const float (*prev_c)[4] = (prev != nullptr && prev->program_snapshot != SIZE_MAX)
        ? prev_programs_[prev->program_snapshot].c : nullptr;
    const float *effective_proj = prev_proj != nullptr ? prev_proj : (prev != nullptr ? prev->projection : nullptr);

    program_scratch_ = *curr.program;
    float interp_proj[16];
    const RecompInterpProgramResult result = recomp_interp_program_constants(match.program_layout,
        prev_c, prev_view, effective_proj, curr, alpha, program_scratch_, interp_proj);
    if (!result.ok) {
        ++telemetry_.prog_cut;
        return false;
    }
    ++telemetry_.prog_ok;

    recompD3dCopyDrawCommandForSubmit(out, curr);
    std::memcpy(out.projection, interp_proj, sizeof out.projection);
    out.program = &program_scratch_;
    if (prev == nullptr || !result.world_ok || !match.interpolate_vertices || curr.vertex_bytes == nullptr) return true;

    vertex_scratch_.resize(vertexBytes(curr));
    if (recomp_interp_vertices(prev_vertices_.data() + prev->vertex_offset,
            curr.vertex_bytes, curr.fvf, curr.vertex_count, curr.vertex_stride,
            alpha, kRecompInterpMaxVertexJump, vertex_scratch_.data())) {
        out.vertex_bytes = vertex_scratch_.data();
    }
    return true;
}

bool D3dFrameInterpolator::interpolateFixed3d(const MatchInfo &match, const PrevDraw *prev,
    const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    ++telemetry_.fixed_total;
    if (prev != nullptr) ++telemetry_.fixed_matched;
    if (prev_view == nullptr || prev_proj == nullptr) {
        ++telemetry_.fixed_no_cam;
        return false;
    }

    float view_interp[16], proj_interp[16], vp_interp[16];
    if (!interpCameraCached(prev_view, prev_proj, curr.interp_view, curr.projection,
            alpha, view_interp, proj_interp, vp_interp)) {
        ++telemetry_.fixed_cam_cut;
        return false;
    }

    float world_interp[4][16];
    const uint32_t count = curr.blend_weight_count + 1u;
    bool all_worlds_ok = true;
    bool any_world_moved = false;
    if (prev != nullptr) {
        for (uint32_t b = 0u; b < count; ++b) {
            if (std::memcmp(prev->world[b], curr.interp_world[b], 64u) == 0) {
                if (any_world_moved) std::memcpy(world_interp[b], curr.interp_world[b], 64u);
                continue;
            }
            if (!any_world_moved) {
                for (uint32_t k = 0u; k < b; ++k) std::memcpy(world_interp[k], curr.interp_world[k], 64u);
                any_world_moved = true;
            }
            if (!recomp_interp_world_matrix(prev->world[b], curr.interp_world[b],
                    alpha, kRecompInterpWorldPosCut, world_interp[b])) {
                all_worlds_ok = false;
                any_world_moved = false;
                ++telemetry_.fixed_world_cut;
                break;
            }
        }
    }
    const float (*const worlds)[16] = any_world_moved ? world_interp : curr.interp_world;

    recompD3dCopyDrawCommandForSubmit(out, curr);
    std::memcpy(out.projection, proj_interp, sizeof out.projection);
    std::memcpy(out.view_projection, vp_interp, sizeof out.view_projection);
    // Consecutive draws often share a world (identity for rain and particles) under one camera.
    if (transform_cache_.valid && std::memcmp(transform_cache_.world, worlds[0], 64u) == 0 &&
        std::memcmp(transform_cache_.vp, vp_interp, 64u) == 0) {
        std::memcpy(out.transform, transform_cache_.transform, 64u);
    } else {
        recomp_interp_mul4(worlds[0], vp_interp, out.transform);
        std::memcpy(transform_cache_.world, worlds[0], 64u);
        std::memcpy(transform_cache_.vp, vp_interp, 64u);
        std::memcpy(transform_cache_.transform, out.transform, 64u);
        transform_cache_.valid = true;
    }
    for (uint32_t b = 1u; b < count; ++b) {
        recomp_interp_mul4(worlds[b], vp_interp, out.blend_transforms[b - 1u]);
    }

    if (out.directional.enabled) {
        if (any_world_moved) {
            for (uint32_t b = 0u; b < count; ++b) {
                std::memcpy(out.directional.world_transforms[b], worlds[b], 64u);
                if (!recomp_d3d_normal_transform(worlds[b], out.directional.normal_transforms[b])) {
                    std::memset(out.directional.normal_transforms[b], 0, 64u);
                }
            }
        }
        if (out.directional.view[3] != 0.0f) {
            const float len = std::sqrt(view_interp[2] * view_interp[2] +
                view_interp[6] * view_interp[6] + view_interp[10] * view_interp[10]);
            if (std::isfinite(len) && len > 0.0f) {
                for (int c = 0; c < 3; ++c) out.directional.view[c] = -view_interp[2 + 4 * c] / len;
            }
        }
    }

    if (out.has_reflection || out.texgen_reflection || out.texgen_projected) {
        for (uint32_t b = 0u; b < count; ++b) {
            float *wv = b == 0u ? out.reflection_world_view : out.reflection_blend_world_view[b - 1u];
            float *normal = b == 0u ? out.reflection_normal : out.reflection_blend_normal[b - 1u];
            recomp_interp_mul4(worlds[b], view_interp, wv);
            if (!out.texgen_projected) {
                const bool ok = out.reflection_normalize
                    ? recomp_d3d_normal_adjugate(wv, normal, nullptr)
                    : recomp_d3d_normal_transform(wv, normal);
                if (!ok) std::memset(normal, 0, 64u);
            }
        }
    }

    if (out.fog_mode != 0u && proj_interp[11] != 0.0f &&
        std::isfinite(proj_interp[11]) && std::isfinite(proj_interp[15])) {
        out.fog_depth[0] = 1.0f / proj_interp[11];
        out.fog_depth[1] = -proj_interp[15] / proj_interp[11];
    }

    if (prev != nullptr && all_worlds_ok && match.interpolate_vertices && curr.vertex_bytes != nullptr) {
        ++telemetry_.fixed_vert_try;
        vertex_scratch_.resize(vertexBytes(curr));
        if (recomp_interp_vertices(prev_vertices_.data() + prev->vertex_offset,
                curr.vertex_bytes, curr.fvf, curr.vertex_count, curr.vertex_stride,
                alpha, kRecompInterpMaxVertexJump, vertex_scratch_.data())) {
            out.vertex_bytes = vertex_scratch_.data();
            ++telemetry_.fixed_vert_ok;
        } else {
            ++telemetry_.fixed_vert_cut;
        }
    }
    return true;
}

bool D3dFrameInterpolator::tryInterpolateDraw(size_t entry_index,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    if (!has_previous_ || entry_index >= matches_.size()) return false;
    const MatchInfo &match = matches_[entry_index];
    if (match.kind == DrawKind::NONE) return false;

    const PrevDraw *prev = match.prev_index != SIZE_MAX ? &prev_draws_[match.prev_index] : nullptr;
    if (match.kind == DrawKind::UI_2D) {
        return interpolateUi2d(match, prev, curr, alpha, out);
    }

    const float *prev_view = nullptr;
    const float *prev_proj = nullptr;
    if (prev != nullptr && prev->has_interp_transforms) {
        prev_view = prev->view;
        prev_proj = prev->projection;
    } else if (match.fallback_camera != nullptr) {
        prev_view = match.fallback_camera->view;
        prev_proj = match.fallback_camera->projection;
    }

    if (match.kind == DrawKind::PROGRAM_3D) {
        return interpolateProgram3d(match, prev, prev_view, prev_proj, curr, alpha, out);
    }
    return interpolateFixed3d(match, prev, prev_view, prev_proj, curr, alpha, out);
}

void D3dFrameInterpolator::interpolateDraw(size_t entry_index,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    if (!tryInterpolateDraw(entry_index, curr, alpha, out)) out = curr;
}

void D3dFrameInterpolator::commit(const D3dCapturePacket &curr_packet)
{
    if (!prepared_) prepare(curr_packet);
    prev_draws_.clear();
    prev_programs_.clear();
    prev_vertices_.clear();
    prev_by_key_.clear();
    prev_cameras_.clear();
    LastKeyMemo<PrevCamera> cameras;
    LastKeyMemo<KeyBucket> buckets;

    for (size_t i = 0u; i < matches_.size(); ++i) {
        const MatchInfo &match = matches_[i];
        if (match.kind == DrawKind::NONE) continue;
        const auto &draw = curr_packet.command(i).data.draw;
        // A line batch counts as its lines, so key buckets and camera picks match unbatched lines.
        const uint32_t merged = curr_packet.mergedDraws(i);

        if (match.kind != DrawKind::UI_2D && draw.has_interp_transforms) {
            PrevCamera &cam = *cameras.get(match.camera_key, [this](uint64_t key) { return &prev_cameras_[key]; });
            const uint32_t indices = draw.index_count / merged;
            if (!cam.valid || indices > cam.indices) {
                std::memcpy(cam.view, draw.interp_view, sizeof cam.view);
                std::memcpy(cam.projection, draw.projection, sizeof cam.projection);
                cam.indices = indices;
                cam.valid = true;
            }
        }

        // Particle floods (e.g. thousands of rain lines) share one key; stop chaining past kMaxBucketMatch
        // so both commit() and prepare() stay strictly O(N) while still interpolating camera motion.
        KeyBucket &bucket = *buckets.get(match.key, [this](uint64_t key) { return &prev_by_key_[key]; });
        bucket.count += merged;
        if (bucket.count > kMaxBucketMatch) continue;

        PrevDraw entry{};
        entry.kind = match.kind;
        entry.key = match.key;
        entry.target_data = logicalTargetId(draw);
        entry.fvf = draw.fvf;
        entry.primitive_type = draw.primitive_type;
        entry.vertex_count = draw.vertex_count;
        entry.vertex_stride = draw.vertex_stride;
        entry.index_count = draw.index_count;
        entry.blend_weight_count = draw.blend_weight_count;
        entry.program_count = draw.program_count;
        entry.has_interp_transforms = draw.has_interp_transforms;
        entry.dynamic_vb = match.mark_dynamic_vb;
        entry.program_snapshot = SIZE_MAX;
        entry.index_hash = match.index_hash;
        entry.vertex_hash = match.vertex_hash;

        if (match.kind == DrawKind::UI_2D) {
            entry.centroid[0] = match.centroid[0];
            entry.centroid[1] = match.centroid[1];
        } else {
            if (draw.has_interp_transforms) {
                const uint32_t worlds = match.kind == DrawKind::FIXED_3D ? (draw.blend_weight_count + 1u) : 1u;
                for (uint32_t b = 0u; b < worlds; ++b) std::memcpy(entry.world[b], draw.interp_world[b], 64u);
                std::memcpy(entry.view, draw.interp_view, sizeof entry.view);
            }
            std::memcpy(entry.projection, draw.projection, sizeof entry.projection);
            if (match.kind == DrawKind::PROGRAM_3D) {
                entry.program_snapshot = prev_programs_.size();
                ProgramSnapshot snap{};
                std::memcpy(snap.c, &draw.program->constants[96u], sizeof snap.c);
                prev_programs_.push_back(snap);
            }
        }

        // Copy full vertex bytes only for 2D UI, small meshes, or meshes seen mutating on CPU.
        const size_t vb_len = vertexBytes(draw);
        if (draw.vertex_bytes != nullptr && vb_len > 0u &&
            (match.kind == DrawKind::UI_2D || vb_len <= 1024u || entry.dynamic_vb)) {
            entry.vertex_offset = prev_vertices_.size();
            entry.vertex_bytes_len = vb_len;
            const auto *bytes = static_cast<const uint8_t *>(draw.vertex_bytes);
            prev_vertices_.insert(prev_vertices_.end(), bytes, bytes + vb_len);
        }

        const size_t idx = prev_draws_.size();
        entry.next_same_key = bucket.head;
        bucket.head = idx;
        prev_draws_.push_back(entry);
    }
    matches_.clear();
    prepared_ = false;
    has_previous_ = true;
}
