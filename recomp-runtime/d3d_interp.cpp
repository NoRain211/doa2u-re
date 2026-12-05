// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp.h"
#include "d3d_draw_model.h"
#include "d3d_env.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>

namespace {

uint64_t fnvMix(uint64_t hash, uint64_t value)
{
    for (int i = 0; i < 8; ++i) {
        hash = (hash ^ ((value >> (i * 8)) & 0xffu)) * 0x100000001b3ull;
    }
    return hash;
}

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

} // namespace

uint64_t recomp_interp_fallback_key(const RecompD3dPresenterDrawCommand &draw)
{
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnvMix(h, logicalTargetId(draw));
    h = fnvMix(h, draw.target.offscreen ? 1u : 0u);
    h = fnvMix(h, draw.fvf);
    h = fnvMix(h, draw.primitive_type);
    h = fnvMix(h, draw.vertex_count);
    h = fnvMix(h, draw.index_count);
    h = fnvMix(h, draw.vertex_stride);
    h = fnvMix(h, draw.blend_weight_count);
    h = fnvMix(h, draw.program_count);
    h = fnvMix(h, draw.has_texture ? draw.texture.data : 0u);
    return h == 0u ? 1u : h;
}

void D3dFrameInterpolator::Telemetry::tickAndLog()
{
    static const bool env_log = [] {
        const char *v = std::getenv("RECOMP_D3D_INTERP_LOG");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    enabled = env_log;
    if (!enabled || ++frames < 60u) return;
    std::fprintf(stderr,
        "recomp d3d interp: 3d=%u match=%u cam_cut=%u world_cut=%u no_cam=%u "
        "vert=%u/%u(cut=%u) prog=%u match=%u ok=%u cut=%u ui=%u match=%u moved=%u cut=%u other=%u\n",
        fixed_total, fixed_matched, fixed_cam_cut, fixed_world_cut, fixed_no_cam,
        fixed_vert_ok, fixed_vert_try, fixed_vert_cut,
        prog_total, prog_matched, prog_ok, prog_cut,
        ui_total, ui_matched, ui_moved, ui_cut, ineligible_draws);
    *this = {};
    enabled = env_log;
}

uint64_t D3dFrameInterpolator::uiSpriteKey(const RecompD3dPresenterDrawCommand &draw, uint64_t index_hash)
{
    uint64_t h = 0xcbf29ce484222325ull;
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
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnvMix(h, logicalTargetId(draw));
    h = fnvMix(h, draw.target.offscreen ? 1u : 0u);
    for (int i = 0; i < 4; ++i) {
        h = fnvMix(h, static_cast<uint64_t>(static_cast<int32_t>(std::lround(draw.viewport[i]))));
    }
    return h;
}

uint64_t D3dFrameInterpolator::hashBytes(const void *data, size_t size)
{
    if (data == nullptr || size == 0u) return 0u;
    uint64_t h = 0xcbf29ce484222325ull ^ size;
    const auto *bytes = static_cast<const uint8_t *>(data);
    // Sample up to 64 words evenly for large buffers; hash every byte for small ones.
    if (size <= 512u) {
        for (size_t i = 0u; i < size; ++i) h = (h ^ bytes[i]) * 0x100000001b3ull;
        return h;
    }
    for (size_t i = 0u; i < 64u; ++i) {
        uint64_t word = 0u;
        const size_t offset = (size - 8u) * i / 63u;
        std::memcpy(&word, bytes + offset, 8u);
        h = (h ^ word) * 0x100000001b3ull;
    }
    return h;
}

void D3dFrameInterpolator::reset()
{
    has_previous_ = false;
    cam_cache_.populated = false;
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

void D3dFrameInterpolator::prepare(const D3dCapturePacket &curr_packet)
{
    cam_cache_.populated = false;
    matches_.assign(curr_packet.count(), MatchInfo{});
    if (!has_previous_) return;

    telemetry_.tickAndLog();
    prev_used_.assign(prev_draws_.size(), 0u);
    bool last_bucket_valid = false;
    uint64_t last_bucket_key = 0u;
    const KeyBucket *last_bucket = nullptr;
    bool last_cam_valid = false;
    uint64_t last_cam_key = 0u;
    const PrevCamera *last_cam = nullptr;
    const auto resolveFallbackCamera = [&](const RecompD3dPresenterDrawCommand &draw) -> const PrevCamera * {
        const uint64_t cam_key = cameraKey(draw);
        if (!last_cam_valid || last_cam_key != cam_key) {
            const auto found_cam = prev_cameras_.find(cam_key);
            last_cam = (found_cam != prev_cameras_.end() && found_cam->second.valid) ? &found_cam->second : nullptr;
            last_cam_key = cam_key;
            last_cam_valid = true;
        }
        return last_cam;
    };

    for (size_t i = 0u; i < curr_packet.count(); ++i) {
        if (curr_packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
        const auto &command = curr_packet.command(i);
        if (command.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW) continue;
        const auto &draw = command.data.draw;

        DrawKind kind = DrawKind::NONE;
        RecompInterpProgramLayout program_layout{};
        if (eligible3dDraw(draw)) {
            kind = DrawKind::FIXED_3D;
        } else if (eligibleProgramDraw(draw)) {
            program_layout = recomp_interp_classify_program(draw);
            if (program_layout.kind != RecompInterpProgramKind::NONE) kind = DrawKind::PROGRAM_3D;
        } else if (eligibleUiDraw(draw)) {
            kind = DrawKind::UI_2D;
        }
        if (kind == DrawKind::NONE) {
            if (telemetry_.enabled) ++telemetry_.ineligible_draws;
            continue;
        }

        MatchInfo &match = matches_[i];
        match.kind = kind;
        match.program_layout = program_layout;

        const size_t ib_len = static_cast<size_t>(draw.index_count) * sizeof(uint16_t);
        uint64_t ib_hash = 0u;
        uint64_t key = 0u;
        float centroid[2] = {0.0f, 0.0f};
        if (kind == DrawKind::UI_2D) {
            if (!uiCentroid(draw, centroid)) {
                match.kind = DrawKind::NONE;
                continue;
            }
            ib_hash = hashBytes(draw.index_bytes, ib_len);
            key = uiSpriteKey(draw, ib_hash);
        } else {
            key = draw.interp_key != 0u ? draw.interp_key : recomp_interp_fallback_key(draw);
        }

        const KeyBucket *bucket = nullptr;
        if (last_bucket_valid && last_bucket_key == key) {
            bucket = last_bucket;
        } else {
            const auto found = prev_by_key_.find(key);
            bucket = found != prev_by_key_.end() ? &found->second : nullptr;
            last_bucket_key = key;
            last_bucket = bucket;
            last_bucket_valid = true;
        }
        if (bucket == nullptr || bucket->count > kMaxBucketMatch) {
            if (kind != DrawKind::UI_2D) match.fallback_camera = resolveFallbackCamera(draw);
            continue;
        }
        if (kind != DrawKind::UI_2D) ib_hash = hashBytes(draw.index_bytes, ib_len);

        size_t best = SIZE_MAX;
        float best_dist2 = 1.0e30f;
        const uint32_t target_id = logicalTargetId(draw);
        for (size_t idx = bucket->head; idx != SIZE_MAX; idx = prev_draws_[idx].next_same_key) {
            if (prev_used_[idx] != 0u) continue;
            const PrevDraw &cand = prev_draws_[idx];
            if (cand.kind != kind || cand.target_data != target_id || cand.fvf != draw.fvf ||
                cand.primitive_type != draw.primitive_type || cand.vertex_count != draw.vertex_count ||
                cand.vertex_stride != draw.vertex_stride || cand.index_count != draw.index_count ||
                cand.blend_weight_count != draw.blend_weight_count || cand.program_count != draw.program_count) {
                continue;
            }
            float dist2 = 0.0f;
            if (kind == DrawKind::FIXED_3D) {
                const float dx = draw.interp_world[0][12] - cand.world[0][12];
                const float dy = draw.interp_world[0][13] - cand.world[0][13];
                const float dz = draw.interp_world[0][14] - cand.world[0][14];
                dist2 = dx * dx + dy * dy + dz * dz;
            } else if (kind == DrawKind::UI_2D) {
                const float dx = centroid[0] - cand.centroid[0];
                const float dy = centroid[1] - cand.centroid[1];
                dist2 = dx * dx + dy * dy;
                if (dist2 > kRecompInterpMaxUiJumpPx * kRecompInterpMaxUiJumpPx) continue;
            } else if (kind == DrawKind::PROGRAM_3D && cand.program_snapshot != SIZE_MAX) {
                const float (*pc)[4] = prev_programs_[cand.program_snapshot].c;
                const unsigned pos_slot =
                    program_layout.kind == RecompInterpProgramKind::WORLD_100_VP_96 ? 100u : 96u;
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
        if (best == SIZE_MAX) {
            if (kind != DrawKind::UI_2D) match.fallback_camera = resolveFallbackCamera(draw);
            continue;
        }

        prev_used_[best] = 1u;
        match.prev_index = best;
        const PrevDraw &prev = prev_draws_[best];
        if (kind != DrawKind::UI_2D && !prev.has_interp_transforms) {
            match.fallback_camera = resolveFallbackCamera(draw);
        }
        const size_t vb_len = static_cast<size_t>(draw.vertex_count) * draw.vertex_stride;
        if (draw.vertex_bytes == nullptr || vb_len == 0u || prev.index_hash != ib_hash) continue;

        if (kind == DrawKind::UI_2D) {
            if (prev.vertex_bytes_len == vb_len &&
                std::memcmp(prev_vertices_.data() + prev.vertex_offset, draw.vertex_bytes, vb_len) != 0) {
                match.interpolate_vertices = true;
            }
        } else {
            const uint64_t vb_hash = hashBytes(draw.vertex_bytes, vb_len);
            const bool changed = vb_hash != prev.vertex_hash ||
                (vb_len <= 1024u && prev.vertex_bytes_len == vb_len &&
                 std::memcmp(prev_vertices_.data() + prev.vertex_offset, draw.vertex_bytes, vb_len) != 0);
            if (changed || prev.dynamic_vb) match.mark_dynamic_vb = true;
            if (changed && prev.vertex_bytes_len == vb_len) match.interpolate_vertices = true;
        }
    }
}

bool D3dFrameInterpolator::interpolateUi2d(const MatchInfo &match, const PrevDraw *prev,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    if (telemetry_.enabled) { ++telemetry_.ui_total; if (prev != nullptr) ++telemetry_.ui_matched; }
    if (prev == nullptr || !match.interpolate_vertices || curr.vertex_bytes == nullptr) return false;
    const size_t vb_len = static_cast<size_t>(curr.vertex_count) * curr.vertex_stride;
    vertex_scratch_.resize(vb_len);
    if (!recomp_interp_ui_vertices(prev_vertices_.data() + prev->vertex_offset,
            curr.vertex_bytes, curr.fvf, curr.vertex_count, curr.vertex_stride,
            alpha, kRecompInterpMaxUiJumpPx, vertex_scratch_.data())) {
        if (telemetry_.enabled) ++telemetry_.ui_cut;
        return false;
    }
    recompD3dCopyDrawCommand(out, curr);
    out.vertex_bytes = vertex_scratch_.data();
    if (telemetry_.enabled) ++telemetry_.ui_moved;
    return true;
}

bool D3dFrameInterpolator::interpolateProgram3d(const MatchInfo &match, const PrevDraw *prev,
    const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out)
{
    if (telemetry_.enabled) { ++telemetry_.prog_total; if (prev != nullptr) ++telemetry_.prog_matched; }
    if (curr.program == nullptr) return false;
    const float (*prev_c)[4] = (prev != nullptr && prev->program_snapshot != SIZE_MAX)
        ? prev_programs_[prev->program_snapshot].c : nullptr;
    const float *effective_proj = prev_proj != nullptr ? prev_proj : (prev != nullptr ? prev->projection : nullptr);

    program_scratch_ = *curr.program;
    bool world_ok = true;
    const bool ok = recomp_interp_program_constants(match.program_layout, prev_c, prev_view,
        effective_proj, curr, alpha, program_scratch_, out, world_ok);
    if (telemetry_.enabled) {
        if (ok) ++telemetry_.prog_ok;
        else ++telemetry_.prog_cut;
    }
    if (!ok) return false;

    float interp_proj[16];
    std::memcpy(interp_proj, out.projection, sizeof interp_proj);
    recompD3dCopyDrawCommand(out, curr);
    std::memcpy(out.projection, interp_proj, sizeof out.projection);
    out.program = &program_scratch_;
    if (prev == nullptr || !world_ok || !match.interpolate_vertices || curr.vertex_bytes == nullptr) return true;

    const size_t vb_len = static_cast<size_t>(curr.vertex_count) * curr.vertex_stride;
    vertex_scratch_.resize(vb_len);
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
    if (telemetry_.enabled) { ++telemetry_.fixed_total; if (prev != nullptr) ++telemetry_.fixed_matched; }
    if (prev_view == nullptr || prev_proj == nullptr) {
        if (telemetry_.enabled) ++telemetry_.fixed_no_cam;
        return false;
    }

    float view_interp[16], proj_interp[16], vp_interp[16];
    if (!interpCameraCached(prev_view, prev_proj, curr.interp_view, curr.projection,
            alpha, view_interp, proj_interp, vp_interp)) {
        if (telemetry_.enabled) ++telemetry_.fixed_cam_cut;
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
                if (telemetry_.enabled) ++telemetry_.fixed_world_cut;
                break;
            }
        }
    }
    const float (*const worlds)[16] = any_world_moved ? world_interp : curr.interp_world;

    recompD3dCopyDrawCommand(out, curr);
    std::memcpy(out.projection, proj_interp, sizeof out.projection);
    std::memcpy(out.view_projection, vp_interp, sizeof out.view_projection);
    recomp_interp_mul4(worlds[0], vp_interp, out.transform);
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
        if (telemetry_.enabled) ++telemetry_.fixed_vert_try;
        const size_t vb_len = static_cast<size_t>(curr.vertex_count) * curr.vertex_stride;
        vertex_scratch_.resize(vb_len);
        if (recomp_interp_vertices(prev_vertices_.data() + prev->vertex_offset,
                curr.vertex_bytes, curr.fvf, curr.vertex_count, curr.vertex_stride,
                alpha, kRecompInterpMaxVertexJump, vertex_scratch_.data())) {
            out.vertex_bytes = vertex_scratch_.data();
            if (telemetry_.enabled) ++telemetry_.fixed_vert_ok;
        } else if (telemetry_.enabled) {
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
    const bool had_previous = has_previous_;
    prev_draws_.clear();
    prev_programs_.clear();
    prev_vertices_.clear();
    prev_by_key_.clear();
    prev_cameras_.clear();
    bool last_cam_valid = false;
    uint64_t last_cam_key = 0u;
    PrevCamera *last_cam = nullptr;
    bool last_bucket_valid = false;
    uint64_t last_bucket_key = 0u;
    KeyBucket *last_bucket = nullptr;

    for (size_t i = 0u; i < curr_packet.count(); ++i) {
        if (curr_packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
        const auto &command = curr_packet.command(i);
        if (command.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW) continue;
        const auto &draw = command.data.draw;

        DrawKind kind = DrawKind::NONE;
        if (eligible3dDraw(draw)) {
            kind = DrawKind::FIXED_3D;
        } else if (eligibleProgramDraw(draw) &&
                   recomp_interp_classify_program(draw).kind != RecompInterpProgramKind::NONE) {
            kind = DrawKind::PROGRAM_3D;
        } else if (eligibleUiDraw(draw)) {
            kind = DrawKind::UI_2D;
        }
        if (kind == DrawKind::NONE) continue;

        if ((kind == DrawKind::FIXED_3D || kind == DrawKind::PROGRAM_3D) && draw.has_interp_transforms) {
            const uint64_t cam_key = cameraKey(draw);
            if (!last_cam_valid || last_cam_key != cam_key) {
                last_cam = &prev_cameras_[cam_key];
                last_cam_key = cam_key;
                last_cam_valid = true;
            }
            PrevCamera &cam = *last_cam;
            if (!cam.valid || draw.index_count > cam.indices) {
                std::memcpy(cam.view, draw.interp_view, sizeof cam.view);
                std::memcpy(cam.projection, draw.projection, sizeof cam.projection);
                cam.indices = draw.index_count;
                cam.valid = true;
            }
        }

        const size_t ib_len = static_cast<size_t>(draw.index_count) * sizeof(uint16_t);
        uint64_t ib_hash = 0u;
        uint64_t entry_key = 0u;
        float entry_centroid[2] = {0.0f, 0.0f};
        if (kind == DrawKind::UI_2D) {
            if (!uiCentroid(draw, entry_centroid)) continue;
            ib_hash = hashBytes(draw.index_bytes, ib_len);
            entry_key = uiSpriteKey(draw, ib_hash);
        } else {
            entry_key = draw.interp_key != 0u ? draw.interp_key : recomp_interp_fallback_key(draw);
        }

        // Particle floods (e.g. thousands of rain lines) share one key; stop chaining past kMaxBucketMatch
        // so both commit() and prepare() stay strictly O(N) while still interpolating camera motion.
        if (!last_bucket_valid || last_bucket_key != entry_key) {
            last_bucket = &prev_by_key_[entry_key];
            last_bucket_key = entry_key;
            last_bucket_valid = true;
        }
        KeyBucket &bucket = *last_bucket;
        if (++bucket.count > kMaxBucketMatch) continue;
        if (kind != DrawKind::UI_2D) ib_hash = hashBytes(draw.index_bytes, ib_len);

        const bool mark_dynamic = had_previous && i < matches_.size() && matches_[i].mark_dynamic_vb;

        PrevDraw entry{};
        entry.kind = kind;
        entry.key = entry_key;
        entry.target_data = logicalTargetId(draw);
        entry.fvf = draw.fvf;
        entry.primitive_type = draw.primitive_type;
        entry.vertex_count = draw.vertex_count;
        entry.vertex_stride = draw.vertex_stride;
        entry.index_count = draw.index_count;
        entry.blend_weight_count = draw.blend_weight_count;
        entry.program_count = draw.program_count;
        entry.has_interp_transforms = draw.has_interp_transforms;
        entry.dynamic_vb = mark_dynamic;
        entry.program_snapshot = SIZE_MAX;
        entry.index_hash = ib_hash;

        if (kind == DrawKind::UI_2D) {
            entry.centroid[0] = entry_centroid[0];
            entry.centroid[1] = entry_centroid[1];
        } else {
            if (draw.has_interp_transforms) {
                const uint32_t worlds = kind == DrawKind::FIXED_3D ? (draw.blend_weight_count + 1u) : 1u;
                for (uint32_t b = 0u; b < worlds; ++b) std::memcpy(entry.world[b], draw.interp_world[b], 64u);
                std::memcpy(entry.view, draw.interp_view, sizeof entry.view);
            }
            std::memcpy(entry.projection, draw.projection, sizeof entry.projection);
            if (kind == DrawKind::PROGRAM_3D) {
                entry.program_snapshot = prev_programs_.size();
                ProgramSnapshot snap{};
                std::memcpy(snap.c, &draw.program->constants[96u], sizeof snap.c);
                prev_programs_.push_back(snap);
            }
        }

        const size_t vb_len = static_cast<size_t>(draw.vertex_count) * draw.vertex_stride;
        if (draw.vertex_bytes != nullptr && vb_len > 0u) {
            entry.vertex_hash = hashBytes(draw.vertex_bytes, vb_len);
            // Copy full vertex bytes only for 2D UI, small meshes, or meshes seen mutating on CPU.
            if (kind == DrawKind::UI_2D || vb_len <= 1024u || entry.dynamic_vb) {
                entry.vertex_offset = prev_vertices_.size();
                entry.vertex_bytes_len = vb_len;
                const auto *bytes = static_cast<const uint8_t *>(draw.vertex_bytes);
                prev_vertices_.insert(prev_vertices_.end(), bytes, bytes + vb_len);
            }
        }

        const size_t idx = prev_draws_.size();
        entry.next_same_key = bucket.head;
        bucket.head = idx;
        prev_draws_.push_back(entry);
    }
    matches_.clear();
    has_previous_ = true;
}

D3dInterpRunner::~D3dInterpRunner()
{
    reset();
}

void D3dInterpRunner::init()
{
    settings_ = recomp_interp_current();
    const char *unpaced_env = std::getenv("RECOMP_UNPACED");
    unpaced_ = unpaced_env != nullptr && unpaced_env[0] != '\0' && unpaced_env[0] != '0';
    perf_log_ = recompD3dEnvFlag("RECOMP_PERF_COUNTER", false);
    reset();
    if (settings_.subframes > 1u) {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation %u fps (%ux)\n",
            settings_.target_fps, settings_.subframes);
    }
}

void D3dInterpRunner::syncMode()
{
    const RecompInterpSettings desired = recomp_interp_current();
    if (desired.subframes == settings_.subframes) return;
    settings_ = desired;
    reset();
    if (desired.subframes > 1u) {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation %u fps (%ux)\n",
            desired.target_fps, desired.subframes);
    } else {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation off (60 fps)\n");
    }
}

void D3dInterpRunner::resetAdaptive()
{
    active_subframes_ = (std::max)(1u, settings_.subframes);
    hold_ticks_ = 0u;
    probe_ticks_ = 0u;
    for (uint32_t &ticks : backoff_ticks_) ticks = kMinHoldTicks;
    overrun_streak_ = 0u;
    last_commit_us_ = 0;
    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = 0u;
}

void D3dInterpRunner::noteTier(uint32_t from, uint32_t to, const char *why) const
{
    if (!perf_log_) return;
    std::fprintf(stderr, "recomp interp: tier %u->%u (%s, hold %u ticks)\n",
        from * 60u, to * 60u, why, hold_ticks_);
}

void D3dInterpRunner::reset()
{
    interpolator_.reset();
    present_window_start_ = {};
    present_count_ = 0u;
    resetAdaptive();
    recomp_interp_publish_output_fps(0u);
}

void D3dInterpRunner::notePresent(bool interpolating)
{
    if (!interpolating) {
        present_window_start_ = {};
        present_count_ = 0u;
        recomp_interp_publish_output_fps(0u);
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (present_window_start_.time_since_epoch().count() == 0) {
        present_window_start_ = now;
        present_count_ = 0u;
        return;
    }
    ++present_count_;
    const double ms = std::chrono::duration<double, std::milli>(now - present_window_start_).count();
    if (ms >= 1000.0) {
        recomp_interp_publish_output_fps(static_cast<uint32_t>(std::lround(present_count_ * 1000.0 / ms)));
        present_window_start_ = now;
        present_count_ = 0u;
    }
}

static int64_t runnerNowUs(const D3dInterpReplayHost &host)
{
    if (host.now_us != nullptr) return host.now_us(host.context);
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

RecompD3dPresenterError D3dInterpRunner::executePass(const D3dCapturePacket &packet, uint32_t sub,
    bool final_sub, float alpha, uint32_t pace_fps, size_t first_draw_index,
    const D3dInterpReplayHost &host)
{
    RecompD3dPresenterCommand scratch_cmd{};
    for (size_t i = 0u; i < packet.count(); ++i) {
        if (host.should_stop != nullptr && host.should_stop(host.context)) break;
        const auto &record = packet.record(i);
        const RecompD3dPresenterCommand *command_ptr =
            record.kind == D3dCapturePacket::COMMAND ? &packet.command(i) : nullptr;
        const bool is_draw = command_ptr != nullptr && command_ptr->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
        try {
            switch (record.kind) {
            case D3dCapturePacket::COMMAND: {
                const auto &command = *command_ptr;
                if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE &&
                    host.draw_coverage != nullptr) {
                    error = host.draw_coverage(host.context, &command.data.draw);
                } else if (command.type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN ||
                           command.type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
                    if (final_sub) error = host.submit(host.context, &command);
                } else if (command.type == RECOMP_D3D_PRESENTER_COMMAND_GAMMA) {
                    if (sub == 0u) error = host.submit(host.context, &command);
                } else if (is_draw && !final_sub) {
                    if (interpolator_.tryInterpolateDraw(i, command.data.draw, alpha, scratch_cmd.data.draw)) {
                        scratch_cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
                        error = host.submit(host.context, &scratch_cmd);
                    } else {
                        error = host.submit(host.context, &command);
                    }
                } else if (command.type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) {
                    scratch_cmd = command;
                    scratch_cmd.data.present.intermediate = !final_sub;
                    scratch_cmd.data.present.pace_fps = pace_fps;
                    if (host.pace_present != nullptr) host.pace_present(host.context, pace_fps);
                    error = host.submit(host.context, &scratch_cmd);
                    if (error == RECOMP_D3D_PRESENTER_OK) notePresent(settings_.subframes > 1u);
                } else {
                    error = host.submit(host.context, &command);
                }
                break;
            }
            case D3dCapturePacket::INVALIDATE:
                // Pre-draw invalidates apply to the whole packet (run once); mid-packet invalidates
                // order draws before vs after an in-place rewrite, so replay them on every subframe.
                if (first_draw_index != SIZE_MAX && i < first_draw_index ? sub == 0u : true) {
                    error = host.release_memory(host.context, record.base, record.size, false);
                }
                break;
            case D3dCapturePacket::RELEASE:
                if (first_draw_index != SIZE_MAX && i < first_draw_index ? sub == 0u : final_sub) {
                    error = host.release_memory(host.context, record.base, record.size, true);
                }
                break;
            case D3dCapturePacket::REPORT:
                if (final_sub && host.report_textures != nullptr) host.report_textures(host.context);
                break;
            }
        } catch (const std::bad_alloc &) {
            error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        } catch (const std::exception &exception) {
            if (host.on_exception != nullptr) host.on_exception(host.context, is_draw, exception.what());
            error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
        } catch (...) {
            if (host.on_exception != nullptr) host.on_exception(host.context, is_draw, nullptr);
            error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
        if (error != RECOMP_D3D_PRESENTER_OK) {
            if (host.on_error != nullptr) {
                if (host.on_error(host.context, record, command_ptr, error)) return error;
            } else if (!is_draw || error == RECOMP_D3D_PRESENTER_CLOSED) {
                return error;
            }
        }
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError D3dInterpRunner::executePacket(const D3dCapturePacket &packet,
    bool allow_interp, bool immediate_present, const D3dInterpReplayHost &host)
{
    if (!allow_interp || settings_.subframes <= 1u) {
        if (host.consume_guest_lag != nullptr) (void)host.consume_guest_lag(host.context);
        const auto error = executePass(packet, 0u, true, 1.0f, 60u, SIZE_MAX, host);
        if (settings_.subframes > 1u) {
            interpolator_.reset();
            resetAdaptive();
        }
        return error;
    }

    unsigned presents = 0u;
    bool has_coverage = false;
    size_t first_draw = SIZE_MAX;
    for (size_t i = 0u; i < packet.count(); ++i) {
        if (packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
        const auto type = packet.command(i).type;
        if (type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) ++presents;
        else if (type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) has_coverage = true;
        else if (type == RECOMP_D3D_PRESENTER_COMMAND_DRAW && first_draw == SIZE_MAX) first_draw = i;
    }
    if (presents != 1u || has_coverage) {
        if (host.consume_guest_lag != nullptr) (void)host.consume_guest_lag(host.context);
        const auto error = executePass(packet, 0u, true, 1.0f, 60u, SIZE_MAX, host);
        interpolator_.reset();
        resetAdaptive();
        return error;
    }

    RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
    if (interpolator_.hasPrevious()) {
        const uint32_t max_sub = settings_.subframes;
        const bool adaptive = max_sub > 1u && !immediate_present && !unpaced_;
        // prepare() and the previous commit() scale with draw count, so both count against the tick.
        const int64_t tick_start_us = adaptive ? runnerNowUs(host) - last_commit_us_ : 0;
        interpolator_.prepare(packet);
        uint32_t target_n = adaptive ? (std::max)(1u, (std::min)(active_subframes_, max_sub)) : max_sub;
        /* The guest waited on the previous packet, so the present grid is behind the
           guest: drop one intermediate subframe at the same slot rate to pay it back
           (e.g. 3 x 4.17 ms) instead of letting the lag grow into a missed guest frame. */
        const bool guest_lag = host.consume_guest_lag != nullptr && host.consume_guest_lag(host.context);
        const bool lag_tick = adaptive && guest_lag && target_n > 1u;
        uint32_t pace_n = target_n;
        if (lag_tick) --target_n;
        int64_t tick_sleep_us = 0;
        bool shrank = false;
        for (uint32_t sub = 0u; sub < target_n; ++sub) {
            if (host.should_stop != nullptr && host.should_stop(host.context)) break;
            if (adaptive && host.take_pace_sleep_us != nullptr) (void)host.take_pace_sleep_us(host.context);
            const bool final_sub = (sub + 1u == target_n);
            const float alpha = final_sub ? 1.0f : static_cast<float>(sub + 1u) / static_cast<float>(target_n);
            error = executePass(packet, sub, final_sub, alpha, pace_n * 60u, first_draw, host);
            if (error != RECOMP_D3D_PRESENTER_OK) break;
            if (adaptive) {
                const int64_t pass_end_us = runnerNowUs(host);
                const int64_t sleep_us = host.take_pace_sleep_us != nullptr
                    ? (std::max)(int64_t{0}, host.take_pace_sleep_us(host.context))
                    : 0;
                tick_sleep_us += sleep_us;
                if (!final_sub) {
                    const int64_t elapsed_us = (std::max)(int64_t{0}, pass_end_us - tick_start_us);
                    /* Project the remaining subframes at the slot cadence they will pace at
                       rather than multiplying a single subframe's jitter across the tick. */
                    while (target_n > sub + 2u &&
                           elapsed_us + static_cast<int64_t>(target_n - 1u - sub) *
                               static_cast<int64_t>(16667u / pace_n) > kShedProjectUs) {
                        --target_n;
                        pace_n = target_n + (lag_tick ? 1u : 0u);
                        shrank = true;
                    }
                }
            }
        }
        if (adaptive && error == RECOMP_D3D_PRESENTER_OK &&
            (host.should_stop == nullptr || !host.should_stop(host.context))) {
            const int64_t tick_elapsed_us = (std::max)(int64_t{0}, runnerNowUs(host) - tick_start_us);
            const bool overran = shrank || (tick_elapsed_us > 17300 && tick_sleep_us < 500);
            if (overran) {
                ++overrun_streak_;
                /* Require sustained overrun (3 ticks, or 2 during probation) before stepping
                   down a tier so one-off shader compiles or DWM jitter never trigger a
                   multi-second 120/180 fps penalty box. */
                const uint32_t needed = probe_ticks_ > 0u ? 2u : 3u;
                if (overrun_streak_ >= needed) {
                    const uint32_t from = active_subframes_;
                    const bool probing = probe_ticks_ > 0u;
                    if (probing) backoff_ticks_[from] = (std::min)(backoff_ticks_[from] * 2u, kMaxHoldTicks);
                    if (active_subframes_ > 1u) --active_subframes_;
                    hold_ticks_ = backoff_ticks_[from];
                    probe_ticks_ = 0u;
                    overrun_streak_ = 0u;
                    noteTier(from, active_subframes_, probing ? "probe failed" : "overrun");
                }
            } else if (!lag_tick) {
                // A clean lag catch-up tick neither counts as an overrun nor as headroom.
                overrun_streak_ = 0u;
                if (probe_ticks_ > 0u) {
                    --probe_ticks_;
                    if (probe_ticks_ == 0u) {
                        backoff_ticks_[active_subframes_] = kMinHoldTicks;
                        if (active_subframes_ < max_sub) hold_ticks_ = backoff_ticks_[active_subframes_ + 1u];
                    }
                } else if (active_subframes_ < max_sub) {
                    if (hold_ticks_ > 0u) --hold_ticks_;
                    if (hold_ticks_ == 0u) {
                        ++active_subframes_;
                        probe_ticks_ = kProbeTicks;
                        noteTier(active_subframes_ - 1u, active_subframes_, "probe");
                    }
                }
            }
            if (perf_log_) {
                perf_sheds_ += shrank ? 1u : 0u;
                perf_lag_drops_ += lag_tick ? 1u : 0u;
                if (++perf_ticks_ >= 60u) {
                    if (perf_sheds_ != 0u || perf_lag_drops_ != 0u) {
                        std::fprintf(stderr, "recomp interp: 1s tier=%u sheds=%u lag_drops=%u\n",
                            active_subframes_ * 60u, perf_sheds_, perf_lag_drops_);
                    }
                    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = 0u;
                }
            }
        }
    } else {
        if (host.consume_guest_lag != nullptr) (void)host.consume_guest_lag(host.context);
        error = executePass(packet, 0u, true, 1.0f, 60u, SIZE_MAX, host);
    }

    if (error == RECOMP_D3D_PRESENTER_OK &&
        (host.should_stop == nullptr || !host.should_stop(host.context))) {
        const int64_t commit_start_us = runnerNowUs(host);
        interpolator_.commit(packet);
        last_commit_us_ = (std::max)(int64_t{0}, runnerNowUs(host) - commit_start_us);
    }
    return error;
}
