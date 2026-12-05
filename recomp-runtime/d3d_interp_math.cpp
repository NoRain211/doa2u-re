// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp_math.h"
#include "d3d_draw_model.h"
#include "d3d_motion.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr float kCameraRotCosHalf = 0.9238795f; // cos(45 deg / 2): >45 deg turn in 1/60s = camera cut
constexpr float kCameraFovCutRatio = 0.25f;

bool finiteMatrix(const float m[16])
{
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i])) return false;
    }
    return true;
}

bool projectionContinuous(const float prev_proj[16], const float curr_proj[16])
{
    if (!finiteMatrix(prev_proj) || !finiteMatrix(curr_proj)) return false;
    const float px_ref = (std::max)(std::fabs(curr_proj[0]), 0.01f);
    const float py_ref = (std::max)(std::fabs(curr_proj[5]), 0.01f);
    return ((prev_proj[0] < 0.0f) == (curr_proj[0] < 0.0f)) &&
        ((prev_proj[5] < 0.0f) == (curr_proj[5] < 0.0f)) &&
        std::fabs(curr_proj[0] - prev_proj[0]) <= kCameraFovCutRatio * px_ref &&
        std::fabs(curr_proj[5] - prev_proj[5]) <= kCameraFovCutRatio * py_ref;
}

bool matricesClose(const float a[16], const float b[16])
{
    float scale = 1.0f;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return false;
        scale = (std::max)(scale, std::fabs(a[i]));
        scale = (std::max)(scale, std::fabs(b[i]));
    }
    const float tol = scale * 0.02f + 1e-3f;
    for (int i = 0; i < 16; ++i) {
        if (std::fabs(a[i] - b[i]) > tol) return false;
    }
    return true;
}

void loadTransposed4(const float c[][4], unsigned base, float out[16])
{
    for (unsigned row = 0u; row < 4u; ++row) {
        for (unsigned col = 0u; col < 4u; ++col) out[row * 4u + col] = c[base + col][row];
    }
}

void storeTransposed4(const float m[16], float c[][4], unsigned base)
{
    for (unsigned row = 0u; row < 4u; ++row) {
        for (unsigned col = 0u; col < 4u; ++col) c[base + col][row] = m[row * 4u + col];
    }
}

void loadTransposed3x4(const float c[][4], unsigned base, float out[16])
{
    for (unsigned row = 0u; row < 4u; ++row) {
        for (unsigned col = 0u; col < 3u; ++col) out[row * 4u + col] = c[base + col][row];
        out[row * 4u + 3u] = (row == 3u) ? 1.0f : 0.0f;
    }
}

void storeTransposed3x4(const float m[16], float c[][4], unsigned base)
{
    for (unsigned row = 0u; row < 4u; ++row) {
        for (unsigned col = 0u; col < 3u; ++col) c[base + col][row] = m[row * 4u + col];
    }
}

void lerpConstantBlock(const float prev[][4], unsigned prev_base,
    const float curr[][4], unsigned curr_base, unsigned count,
    float alpha, float out[][4], unsigned out_base)
{
    for (unsigned r = 0u; r < count; ++r) {
        for (unsigned k = 0u; k < 4u; ++k) {
            const float a = prev[prev_base + r][k];
            const float b = curr[curr_base + r][k];
            if (std::isfinite(a) && std::isfinite(b)) out[out_base + r][k] = a + alpha * (b - a);
        }
    }
}

float dot3(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

void cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

float length3(const float v[3])
{
    return std::sqrt(dot3(v, v));
}

void slerpQuat(const float q0[4], const float q1_in[4], float alpha, float out[4])
{
    float q1[4] = {q1_in[0], q1_in[1], q1_in[2], q1_in[3]};
    float dot = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3];
    if (dot < 0.0f) {
        dot = -dot;
        for (int i = 0; i < 4; ++i) q1[i] = -q1[i];
    }
    float w0 = 1.0f - alpha;
    float w1 = alpha;
    if (dot <= 0.9995f) {
        const float theta = std::acos((std::min)(dot, 1.0f));
        const float sin_theta = std::sin(theta);
        w0 = std::sin((1.0f - alpha) * theta) / sin_theta;
        w1 = std::sin(alpha * theta) / sin_theta;
    }
    float len2 = 0.0f;
    for (int i = 0; i < 4; ++i) {
        out[i] = w0 * q0[i] + w1 * q1[i];
        len2 += out[i] * out[i];
    }
    const float inv = len2 > 0.0f ? 1.0f / std::sqrt(len2) : 1.0f;
    for (int i = 0; i < 4; ++i) out[i] *= inv;
}

struct Trs {
    float pos[3];
    float quat[4];   // (x, y, z, w), unit length
    float scale[3];  // scale[0] carries negative sign for reflections
};

bool decomposeWorld(const float m[16], Trs &out)
{
    out = {};
    if (!finiteMatrix(m)) return false;
    if (std::fabs(m[3]) > 1e-4f || std::fabs(m[7]) > 1e-4f ||
        std::fabs(m[11]) > 1e-4f || std::fabs(m[15] - 1.0f) > 1e-3f) {
        return false;
    }
    out.pos[0] = m[12];
    out.pos[1] = m[13];
    out.pos[2] = m[14];

    float r0[3] = {m[0], m[1], m[2]};
    float r1[3] = {m[4], m[5], m[6]};
    float r2[3] = {m[8], m[9], m[10]};
    float sx = length3(r0), sy = length3(r1), sz = length3(r2);
    if (sx < 1e-6f || sy < 1e-6f || sz < 1e-6f) return false;

    for (int i = 0; i < 3; ++i) {
        r0[i] /= sx;
        r1[i] /= sy;
        r2[i] /= sz;
    }
    if (std::fabs(dot3(r0, r1)) > 0.05f || std::fabs(dot3(r1, r2)) > 0.05f ||
        std::fabs(dot3(r0, r2)) > 0.05f) {
        return false;
    }

    float c12[3];
    cross3(r1, r2, c12);
    if (dot3(r0, c12) < 0.0f) {
        sx = -sx;
        for (int i = 0; i < 3; ++i) r0[i] = -r0[i];
    }

    // Gram-Schmidt polish to guarantee R is strictly in SO(3).
    const float d01 = dot3(r0, r1);
    for (int i = 0; i < 3; ++i) r1[i] -= d01 * r0[i];
    const float l1 = length3(r1);
    if (l1 < 1e-6f) return false;
    for (int i = 0; i < 3; ++i) r1[i] /= l1;
    cross3(r0, r1, r2);

    out.scale[0] = sx;
    out.scale[1] = sy;
    out.scale[2] = sz;

    // Row-vector rotation matrix to unit quaternion (Shepperd's method).
    const float trace = r0[0] + r1[1] + r2[2];
    float x, y, z, w;
    if (trace > 0.0f) {
        const float s = 2.0f * std::sqrt(1.0f + trace);
        w = 0.25f * s;
        x = (r1[2] - r2[1]) / s;
        y = (r2[0] - r0[2]) / s;
        z = (r0[1] - r1[0]) / s;
    } else if (r0[0] >= r1[1] && r0[0] >= r2[2]) {
        const float s = 2.0f * std::sqrt(1.0f + r0[0] - r1[1] - r2[2]);
        x = 0.25f * s;
        w = (r1[2] - r2[1]) / s;
        y = (r0[1] + r1[0]) / s;
        z = (r2[0] + r0[2]) / s;
    } else if (r1[1] >= r2[2]) {
        const float s = 2.0f * std::sqrt(1.0f + r1[1] - r0[0] - r2[2]);
        y = 0.25f * s;
        w = (r2[0] - r0[2]) / s;
        x = (r0[1] + r1[0]) / s;
        z = (r1[2] + r2[1]) / s;
    } else {
        const float s = 2.0f * std::sqrt(1.0f + r2[2] - r0[0] - r1[1]);
        z = 0.25f * s;
        w = (r0[1] - r1[0]) / s;
        x = (r2[0] + r0[2]) / s;
        y = (r1[2] + r2[1]) / s;
    }
    const float qlen = std::sqrt(x * x + y * y + z * z + w * w);
    if (!std::isfinite(qlen) || qlen < 1e-6f) return false;
    out.quat[0] = x / qlen;
    out.quat[1] = y / qlen;
    out.quat[2] = z / qlen;
    out.quat[3] = w / qlen;
    return true;
}

void composeWorld(const Trs &trs, float out[16])
{
    const float x = trs.quat[0], y = trs.quat[1], z = trs.quat[2], w = trs.quat[3];
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    const float sx = trs.scale[0], sy = trs.scale[1], sz = trs.scale[2];
    out[0] = (1.0f - 2.0f * (yy + zz)) * sx;
    out[1] = (2.0f * (xy + wz)) * sx;
    out[2] = (2.0f * (xz - wy)) * sx;
    out[3] = 0.0f;

    out[4] = (2.0f * (xy - wz)) * sy;
    out[5] = (1.0f - 2.0f * (xx + zz)) * sy;
    out[6] = (2.0f * (yz + wx)) * sy;
    out[7] = 0.0f;

    out[8] = (2.0f * (xz + wy)) * sz;
    out[9] = (2.0f * (yz - wx)) * sz;
    out[10] = (1.0f - 2.0f * (xx + yy)) * sz;
    out[11] = 0.0f;

    out[12] = trs.pos[0];
    out[13] = trs.pos[1];
    out[14] = trs.pos[2];
    out[15] = 1.0f;
}

/* Decomposes prev and curr, rejects a mirror flip, a move past pos_cut or a
   turn below min_quat_dot, and composes the TRS blend at alpha into out. */
bool interpTrs(const float prev[16], const float curr[16], float alpha,
    float pos_cut, float min_quat_dot, float out[16])
{
    Trs t0{}, t1{};
    if (!decomposeWorld(prev, t0) || !decomposeWorld(curr, t1) ||
        (t0.scale[0] < 0.0f) != (t1.scale[0] < 0.0f)) {
        return false;
    }
    const float dx = t1.pos[0] - t0.pos[0];
    const float dy = t1.pos[1] - t0.pos[1];
    const float dz = t1.pos[2] - t0.pos[2];
    if (dx * dx + dy * dy + dz * dz > pos_cut * pos_cut) return false;
    const float qdot = std::fabs(t0.quat[0] * t1.quat[0] + t0.quat[1] * t1.quat[1] +
        t0.quat[2] * t1.quat[2] + t0.quat[3] * t1.quat[3]);
    if (qdot < min_quat_dot) return false;
    Trs blended{};
    for (int i = 0; i < 3; ++i) {
        blended.pos[i] = t0.pos[i] + alpha * (t1.pos[i] - t0.pos[i]);
        blended.scale[i] = t0.scale[i] + alpha * (t1.scale[i] - t0.scale[i]);
    }
    slerpQuat(t0.quat, t1.quat, alpha, blended.quat);
    composeWorld(blended, out);
    return true;
}

bool interpVpConstants(unsigned vp_base, const float (*prev_c96_119)[4],
    const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha,
    float out_vp[16], float out_view[16], float out_proj[16], bool &have_view)
{
    have_view = false;
    if (curr.program == nullptr) return false;
    float curr_vp[16];
    loadTransposed4(curr.program->constants, vp_base, curr_vp);
    if (!finiteMatrix(curr_vp)) return false;

    if (curr.has_interp_transforms && prev_view != nullptr && prev_proj != nullptr) {
        float dev_vp[16];
        recomp_interp_mul4(curr.interp_view, curr.projection, dev_vp);
        if (matricesClose(curr_vp, dev_vp)) {
            if (!recomp_interp_camera(prev_view, prev_proj, curr.interp_view, curr.projection,
                    alpha, out_view, out_proj)) {
                return false;
            }
            recomp_interp_mul4(out_view, out_proj, out_vp);
            have_view = true;
            return true;
        }
    }
    if (prev_c96_119 == nullptr || prev_proj == nullptr) return false;
    float prev_vp[16], inv_prev_p[16], inv_curr_p[16];
    loadTransposed4(prev_c96_119, vp_base - 96u, prev_vp);
    if (!finiteMatrix(prev_vp) ||
        !recomp_motion_invert(prev_proj, inv_prev_p) ||
        !recomp_motion_invert(curr.projection, inv_curr_p)) {
        return false;
    }
    float prev_v[16], curr_v[16];
    recomp_interp_mul4(prev_vp, inv_prev_p, prev_v);
    recomp_interp_mul4(curr_vp, inv_curr_p, curr_v);
    if (!recomp_interp_camera(prev_v, prev_proj, curr_v, curr.projection, alpha, out_view, out_proj)) {
        return false;
    }
    recomp_interp_mul4(out_view, out_proj, out_vp);
    have_view = true;
    return true;
}

} // namespace

void recomp_interp_mul4(const float left[16], const float right[16], float out[16])
{
    float tmp[16];
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += left[row * 4 + k] * right[k * 4 + col];
            tmp[row * 4 + col] = sum;
        }
    }
    std::memcpy(out, tmp, sizeof tmp);
}

bool recomp_interp_world_matrix(const float prev[16], const float curr[16],
    float alpha, float pos_cut, float out[16])
{
    if (interpTrs(prev, curr, alpha, pos_cut, 0.0f, out)) return true;
    std::memcpy(out, curr, 16u * sizeof(float));
    return false;
}

bool recomp_interp_camera(const float prev_view[16], const float prev_proj[16],
    const float curr_view[16], const float curr_proj[16], float alpha,
    float out_view[16], float out_proj[16])
{
    auto snap = [&] {
        std::memcpy(out_view, curr_view, 16u * sizeof(float));
        std::memcpy(out_proj, curr_proj, 16u * sizeof(float));
        return false;
    };
    if (!finiteMatrix(prev_view) || !finiteMatrix(curr_view) ||
        !projectionContinuous(prev_proj, curr_proj)) {
        return snap();
    }
    // Invert world-to-camera -> camera-to-world so orbiting cameras interpolate
    // smoothly along world eye position instead of wobbling in camera space.
    float prev_cam[16], curr_cam[16], cam_interp[16];
    if (!recomp_motion_invert(prev_view, prev_cam) ||
        !recomp_motion_invert(curr_view, curr_cam) ||
        !interpTrs(prev_cam, curr_cam, alpha, kRecompInterpCameraPosCut, kCameraRotCosHalf, cam_interp) ||
        !recomp_motion_invert(cam_interp, out_view)) {
        return snap();
    }
    for (int i = 0; i < 16; ++i) out_proj[i] = prev_proj[i] + alpha * (curr_proj[i] - prev_proj[i]);
    return true;
}

bool recomp_interp_vertices(const void *prev_bytes, const void *curr_bytes,
    uint32_t fvf, uint32_t vertex_count, uint32_t vertex_stride,
    float alpha, float max_jump, void *out_bytes)
{
    if (prev_bytes == nullptr || curr_bytes == nullptr || out_bytes == nullptr ||
        vertex_count == 0u || vertex_stride < 12u) {
        return false;
    }
    RecompD3dVertexLayout layout{};
    if (!recomp_d3d_fvf_layout(fvf, &layout) || layout.pretransformed ||
        layout.position_offset + 12u > vertex_stride) {
        return false;
    }
    const bool has_normal = layout.normal_offset != RECOMP_D3D_FVF_ABSENT &&
        layout.normal_offset + 12u <= vertex_stride;
    const size_t total_bytes = static_cast<size_t>(vertex_count) * vertex_stride;
    const auto *src0 = static_cast<const uint8_t *>(prev_bytes);
    const auto *src1 = static_cast<const uint8_t *>(curr_bytes);
    auto *dst = static_cast<uint8_t *>(out_bytes);
    std::memcpy(dst, src1, total_bytes);

    const float max_jump_sq = max_jump * max_jump;
    const uint32_t jump_limit = vertex_count / 4u;
    uint32_t jumped = 0u;
    for (uint32_t i = 0u; i < vertex_count; ++i) {
        const size_t base = static_cast<size_t>(i) * vertex_stride;
        float p0[3], p1[3];
        std::memcpy(p0, src0 + base + layout.position_offset, sizeof p0);
        std::memcpy(p1, src1 + base + layout.position_offset, sizeof p1);
        const float dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (!std::isfinite(d2) || d2 > max_jump_sq) {
            if (++jumped > jump_limit) return false;
            continue;
        }
        const float p[3] = {p0[0] + alpha * dx, p0[1] + alpha * dy, p0[2] + alpha * dz};
        std::memcpy(dst + base + layout.position_offset, p, sizeof p);
        if (has_normal) {
            float n0[3], n1[3];
            std::memcpy(n0, src0 + base + layout.normal_offset, sizeof n0);
            std::memcpy(n1, src1 + base + layout.normal_offset, sizeof n1);
            float n[3] = {
                n0[0] + alpha * (n1[0] - n0[0]),
                n0[1] + alpha * (n1[1] - n0[1]),
                n0[2] + alpha * (n1[2] - n0[2]),
            };
            const float len2 = dot3(n, n);
            if (std::isfinite(len2) && len2 > 1e-12f) {
                const float inv = 1.0f / std::sqrt(len2);
                n[0] *= inv;
                n[1] *= inv;
                n[2] *= inv;
                std::memcpy(dst + base + layout.normal_offset, n, sizeof n);
            }
        }
    }
    return true;
}

bool recomp_interp_ui_vertices(const void *prev_bytes, const void *curr_bytes,
    uint32_t fvf, uint32_t vertex_count, uint32_t vertex_stride,
    float alpha, float max_jump_px, void *out_bytes)
{
    if (prev_bytes == nullptr || curr_bytes == nullptr || out_bytes == nullptr ||
        vertex_count == 0u || vertex_stride < 16u) {
        return false;
    }
    RecompD3dVertexLayout layout{};
    if (!recomp_d3d_fvf_layout(fvf, &layout) || !layout.pretransformed ||
        layout.position_offset + 16u > vertex_stride) {
        return false;
    }
    const size_t total_bytes = static_cast<size_t>(vertex_count) * vertex_stride;
    const auto *src0 = static_cast<const uint8_t *>(prev_bytes);
    const auto *src1 = static_cast<const uint8_t *>(curr_bytes);
    auto *dst = static_cast<uint8_t *>(out_bytes);
    std::memcpy(dst, src1, total_bytes);

    const float max_jump_sq = max_jump_px * max_jump_px;
    for (uint32_t i = 0u; i < vertex_count; ++i) {
        const size_t base = static_cast<size_t>(i) * vertex_stride;
        float p0[2], p1[2];
        std::memcpy(p0, src0 + base + layout.position_offset, sizeof p0);
        std::memcpy(p1, src1 + base + layout.position_offset, sizeof p1);
        const float dx = p1[0] - p0[0], dy = p1[1] - p0[1];
        const float d2 = dx * dx + dy * dy;
        if (!std::isfinite(d2) || d2 > max_jump_sq) return false;
        const float xy[2] = {p0[0] + alpha * dx, p0[1] + alpha * dy};
        std::memcpy(dst + base + layout.position_offset, xy, sizeof xy);
    }
    return true;
}

RecompInterpProgramLayout recomp_interp_classify_program(const RecompD3dPresenterDrawCommand &draw)
{
    RecompInterpProgramLayout layout{};
    if (draw.program == nullptr || draw.program_count == 0u || draw.program_count > RECOMP_D3D_BOOT_PROGRAM_TOKENS) return layout;

    // NV2A vertex program token fields, as d3d_vertex_program.cpp decodes them.
    constexpr uint32_t kInputShift = 9u, kConstShift = 13u, kMacShift = 21u; // token word 1
    constexpr uint32_t kMuxBShift = 11u, kMuxAShift = 26u;                   // token word 2
    constexpr uint32_t kMuxCShift = 28u;                                     // token word 3
    constexpr uint32_t kMuxTemp = 1u, kMuxInput = 2u, kMuxConst = 3u;
    constexpr uint32_t kMacAdd = 3u, kMacDp3 = 5u, kMacDp4 = 7u;

    uint32_t dp4_v0 = 0u, dp4_reg = 0u, dp3_reg = 0u;
    bool uses_eye_113 = false;
    for (uint32_t i = 0u; i < draw.program_count; ++i) {
        const uint32_t a = draw.program->tokens[i][1];
        const uint32_t b = draw.program->tokens[i][2];
        const uint32_t c = draw.program->tokens[i][3];
        const uint32_t mac = (a >> kMacShift) & 15u;
        const uint32_t attr = (a >> kInputShift) & 15u;
        const uint32_t cnst = (a >> kConstShift) & 255u;
        if (cnst < 96u || cnst >= 120u) continue;
        const uint32_t xm = (b >> kMuxAShift) & 3u, ym = (b >> kMuxBShift) & 3u, zm = (c >> kMuxCShift) & 3u;
        const uint32_t bit = 1u << (cnst - 96u);
        if (mac == kMacDp4 && (xm == kMuxConst || ym == kMuxConst)) {
            if ((xm == kMuxInput || ym == kMuxInput) && attr == 0u) dp4_v0 |= bit;
            else if (xm == kMuxTemp || ym == kMuxTemp) dp4_reg |= bit;
        } else if (mac == kMacDp3 && (xm == kMuxConst || ym == kMuxConst) && (xm == kMuxTemp || ym == kMuxTemp)) {
            dp3_reg |= bit;
        } else if (mac == kMacAdd && cnst == 113u && (xm == kMuxConst || zm == kMuxConst)) {
            uses_eye_113 = true;
        }
    }

    constexpr uint32_t k96_99 = 0x0fu, k96_98 = 0x07u, k100_102 = 0x70u;
    constexpr uint32_t k100_103 = 0xf0u, k104_107 = 0xf00u, k116_119 = 0xf00000u;
    if ((dp4_v0 & k100_103) == k100_103 && (dp4_reg & k96_99) == k96_99) {
        layout.kind = RecompInterpProgramKind::WORLD_100_VP_96;
        layout.has_eye_113 = uses_eye_113;
    } else if ((dp4_v0 & k96_98) == k96_98 && (dp4_v0 & 0x08u) == 0u &&
               (dp4_reg & k100_103) == k100_103) {
        layout.kind = RecompInterpProgramKind::WORLD3X4_96_VP_100;
        layout.has_texproj_104 = ((dp4_reg & k104_107) == k104_107);
    } else if ((dp4_v0 & k96_99) == k96_99) {
        layout.kind = RecompInterpProgramKind::WVP_96;
        layout.has_texproj_100 = ((dp4_v0 & k100_103) == k100_103);
        layout.has_texproj_116 = ((dp4_v0 & k116_119) == k116_119);
        layout.has_rot3x3_100 = ((dp3_reg & k100_102) == k100_102);
    }
    return layout;
}

RecompInterpProgramResult recomp_interp_program_constants(const RecompInterpProgramLayout &layout,
    const float (*prev_c96_119)[4], const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha,
    RecompD3dVertexProgram &out_program, float out_proj[16])
{
    RecompInterpProgramResult result{};
    if (curr.program == nullptr) return result;
    const auto &curr_c = curr.program->constants;
    auto &out_c = out_program.constants;
    if (layout.kind == RecompInterpProgramKind::WORLD_100_VP_96 ||
        layout.kind == RecompInterpProgramKind::WORLD3X4_96_VP_100) {
        const bool is_3x4 = layout.kind == RecompInterpProgramKind::WORLD3X4_96_VP_100;
        const unsigned vp_base = is_3x4 ? 100u : 96u;
        const unsigned world_base = is_3x4 ? 96u : 100u;
        float vp_interp[16], view_interp[16], proj_interp[16];
        bool have_view = false;
        if (!interpVpConstants(vp_base, prev_c96_119, prev_view, prev_proj, curr, alpha,
                vp_interp, view_interp, proj_interp, have_view)) {
            return result;
        }
        std::memcpy(out_proj, proj_interp, 16u * sizeof(float));

        float curr_w[16], world_interp[16];
        if (is_3x4) loadTransposed3x4(curr_c, world_base, curr_w);
        else loadTransposed4(curr_c, world_base, curr_w);
        if (prev_c96_119 != nullptr) {
            float prev_w[16];
            if (is_3x4) loadTransposed3x4(prev_c96_119, world_base - 96u, prev_w);
            else loadTransposed4(prev_c96_119, world_base - 96u, prev_w);
            result.world_ok = recomp_interp_world_matrix(prev_w, curr_w, alpha, kRecompInterpWorldPosCut, world_interp);
        } else {
            std::memcpy(world_interp, curr_w, sizeof world_interp);
        }
        storeTransposed4(vp_interp, out_c, vp_base);
        if (is_3x4) storeTransposed3x4(world_interp, out_c, world_base);
        else storeTransposed4(world_interp, out_c, world_base);

        if (layout.has_eye_113) {
            if (prev_c96_119 != nullptr) {
                const float *e0 = prev_c96_119[113u - 96u];
                const float *e1 = curr_c[113u];
                const float dx = e1[0] - e0[0], dy = e1[1] - e0[1], dz = e1[2] - e0[2];
                if (std::isfinite(dx) && std::isfinite(dy) && std::isfinite(dz) &&
                    dx * dx + dy * dy + dz * dz <= kRecompInterpCameraPosCut * kRecompInterpCameraPosCut) {
                    out_c[113u][0] = e0[0] + alpha * dx;
                    out_c[113u][1] = e0[1] + alpha * dy;
                    out_c[113u][2] = e0[2] + alpha * dz;
                }
            } else if (have_view) {
                float cam_interp[16];
                if (recomp_motion_invert(view_interp, cam_interp)) {
                    out_c[113u][0] = cam_interp[12];
                    out_c[113u][1] = cam_interp[13];
                    out_c[113u][2] = cam_interp[14];
                }
            }
        }
        if (layout.has_texproj_104 && prev_c96_119 != nullptr) {
            lerpConstantBlock(prev_c96_119, 104u - 96u, curr_c, 104u, 4u, alpha, out_c, 104u);
        }
        result.ok = true;
        return result;
    }

    if (layout.kind != RecompInterpProgramKind::WVP_96) return result;
    float curr_wvp[16];
    loadTransposed4(curr_c, 96u, curr_wvp);
    if (!finiteMatrix(curr_wvp)) return result;

    bool ok = false;
    if (curr.has_interp_transforms && prev_view != nullptr && prev_proj != nullptr) {
        float curr_vp[16], inv_curr_vp[16], curr_w[16];
        recomp_interp_mul4(curr.interp_view, curr.projection, curr_vp);
        Trs curr_trs{};
        if (recomp_motion_invert(curr_vp, inv_curr_vp)) {
            recomp_interp_mul4(curr_wvp, inv_curr_vp, curr_w);
            if (decomposeWorld(curr_w, curr_trs)) {
                float view_interp[16], proj_interp[16];
                if (!recomp_interp_camera(prev_view, prev_proj, curr.interp_view, curr.projection,
                        alpha, view_interp, proj_interp)) {
                    return result;
                }
                float world_interp[16];
                std::memcpy(world_interp, curr_w, sizeof world_interp);
                if (prev_c96_119 != nullptr) {
                    float prev_wvp[16], prev_vp[16], inv_prev_vp[16], prev_w[16];
                    loadTransposed4(prev_c96_119, 0u, prev_wvp);
                    recomp_interp_mul4(prev_view, prev_proj, prev_vp);
                    if (finiteMatrix(prev_wvp) && recomp_motion_invert(prev_vp, inv_prev_vp)) {
                        recomp_interp_mul4(prev_wvp, inv_prev_vp, prev_w);
                        result.world_ok = recomp_interp_world_matrix(
                            prev_w, curr_w, alpha, kRecompInterpWorldPosCut, world_interp);
                    }
                }
                float vp_interp[16], wvp_interp[16];
                recomp_interp_mul4(view_interp, proj_interp, vp_interp);
                recomp_interp_mul4(world_interp, vp_interp, wvp_interp);
                storeTransposed4(wvp_interp, out_c, 96u);
                std::memcpy(out_proj, proj_interp, 16u * sizeof(float));
                ok = true;
            }
        }
    }
    // Custom-camera WVP fallback (e.g. shadow light camera or synthetic tests without interp_view).
    if (!ok && prev_c96_119 != nullptr && prev_proj != nullptr) {
        float prev_wvp[16], inv_prev_p[16], inv_curr_p[16];
        loadTransposed4(prev_c96_119, 0u, prev_wvp);
        if (projectionContinuous(prev_proj, curr.projection) && finiteMatrix(prev_wvp) &&
            recomp_motion_invert(prev_proj, inv_prev_p) &&
            recomp_motion_invert(curr.projection, inv_curr_p)) {
            float prev_wv[16], curr_wv[16], wv_interp[16];
            recomp_interp_mul4(prev_wvp, inv_prev_p, prev_wv);
            recomp_interp_mul4(curr_wvp, inv_curr_p, curr_wv);
            if (recomp_interp_world_matrix(prev_wv, curr_wv, alpha, kRecompInterpCameraPosCut, wv_interp)) {
                float proj_interp[16], wvp_interp[16];
                for (int k = 0; k < 16; ++k) proj_interp[k] = prev_proj[k] + alpha * (curr.projection[k] - prev_proj[k]);
                recomp_interp_mul4(wv_interp, proj_interp, wvp_interp);
                storeTransposed4(wvp_interp, out_c, 96u);
                std::memcpy(out_proj, proj_interp, 16u * sizeof(float));
                ok = true;
            }
        }
    }
    if (!ok) return result;
    result.ok = true;

    if (prev_c96_119 != nullptr) {
        if (layout.has_texproj_100) {
            lerpConstantBlock(prev_c96_119, 100u - 96u, curr_c, 100u, 4u, alpha, out_c, 100u);
        }
        if (layout.has_texproj_116) {
            lerpConstantBlock(prev_c96_119, 116u - 96u, curr_c, 116u, 4u, alpha, out_c, 116u);
        }
        if (layout.has_rot3x3_100) {
            float r0[16], r1[16], r_out[16];
            loadTransposed3x4(prev_c96_119, 100u - 96u, r0);
            loadTransposed3x4(curr_c, 100u, r1);
            r0[12] = r0[13] = r0[14] = 0.0f;
            r1[12] = r1[13] = r1[14] = 0.0f;
            if (recomp_interp_world_matrix(r0, r1, alpha, kRecompInterpWorldPosCut, r_out)) {
                for (unsigned row = 0u; row < 3u; ++row) {
                    for (unsigned col = 0u; col < 3u; ++col) {
                        out_c[100u + col][row] = r_out[row * 4u + col];
                    }
                }
            } else {
                lerpConstantBlock(prev_c96_119, 100u - 96u, curr_c, 100u, 3u, alpha, out_c, 100u);
            }
        }
    }
    return result;
}
