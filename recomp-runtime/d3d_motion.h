// SPDX-License-Identifier: GPL-3.0-or-later
/* Sub-pixel jitter and camera motion vectors, the inputs a temporal upscaler
   such as DLSS needs. The game supplies neither, so both presenters derive
   them; everything is opt-in:

     RECOMP_D3D_MOTION_VECTORS=1  compute the scene's camera motion each frame
     RECOMP_D3D_JITTER=1          offset 3D scene draws by a Halton (2, 3)
                                  pattern of 8 phases; implies motion vectors
     RECOMP_D3D_MOTION_DEBUG=1    blend the vectors over the scene: grey is
                                  still, hue is direction, saturation is
                                  length (16 px is full); implies motion vectors

   Jitter alone makes the picture shimmer; it is meant for an upscaler.

   A scene draw goes into the main colour and depth target, is depth-tested and
   depth-written and is not pretransformed (ambient occlusion's test). Scene
   draws take the jitter in clip space through the draw constants' taa_jitter,
   except while a visibility test counts: the glare fade reads those counts, so
   they stay unjittered. The fixed-function scene draw with the most indices
   names the frame's camera (its view times projection, captured by the D3D8
   adapter).

   At the first pretransformed draw into the main target after the scene, so
   after the fighters, or at a back-buffer copy or PRESENT, a full-screen pass
   reads the main depth, removes the jitter, unprojects with this frame's camera
   and projects with last frame's. The result is an R16G16_FLOAT target at the
   main target's size, in host pixels from the current to the previous position
   (the DLSS convention). A frame without a camera, or the first one, is zero,
   and so is the target after a frame with no scene draw.
   Objects that move on their own are not captured yet: they get the camera's
   motion. */
#ifndef DOA2U_RECOMP_D3D_MOTION_H
#define DOA2U_RECOMP_D3D_MOTION_H

#include "d3d_ao.h"

#include <cmath>
#include <cstdint>
#include <cstring>

struct RecompMotionSettings {
    bool vectors = false;
    bool jitter = false;
    bool debug = false;
};

inline RecompMotionSettings recomp_motion_env()
{
    RecompMotionSettings settings;
    settings.jitter = recompD3dEnvFlag("RECOMP_D3D_JITTER", false);
    settings.debug = recompD3dEnvFlag("RECOMP_D3D_MOTION_DEBUG", false);
    settings.vectors = settings.jitter || settings.debug ||
        recompD3dEnvFlag("RECOMP_D3D_MOTION_VECTORS", false);
    return settings;
}

constexpr uint32_t kRecompMotionJitterPhases = 8u;

// Halton low-discrepancy sequence, the pattern temporal upscalers expect; index starts at 1.
inline float recomp_motion_halton(uint32_t index, uint32_t base)
{
    float result = 0.0f, fraction = 1.0f;
    for (; index != 0u; index /= base) {
        fraction /= static_cast<float>(base);
        result += fraction * static_cast<float>(index % base);
    }
    return result;
}

// A frame's jitter in host pixels, each axis in [-0.5, 0.5).
inline void recomp_motion_jitter(uint32_t frame, float out[2])
{
    const uint32_t phase = frame % kRecompMotionJitterPhases + 1u;
    out[0] = recomp_motion_halton(phase, 2u) - 0.5f;
    out[1] = recomp_motion_halton(phase, 3u) - 0.5f;
}

/* One frame's scene camera: row-vector view x projection, the viewport it
   drew with in host pixels (x, y, width, height, min and max depth), the
   jitter baked into that frame and how many indices the naming draw had. */
struct RecompMotionCamera {
    float view_projection[16];
    float viewport[6];
    float jitter[2];
    uint32_t indices;
    bool valid;
};

/* Takes the draw's camera when it is the frame's largest fixed-function scene
   draw so far. A zero or non-finite matrix, or an empty viewport, is skipped. */
inline void recomp_motion_offer_camera(RecompMotionCamera &camera, const float view_projection[16],
    const float viewport[6], const float jitter[2], uint32_t indices)
{
    if (camera.valid && indices <= camera.indices) return;
    if (!(viewport[2] > 0.0f) || !(viewport[3] > 0.0f) || !(viewport[5] > viewport[4])) return;
    bool any = false;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(view_projection[i])) return;
        any = any || view_projection[i] != 0.0f;
    }
    if (!any) return;
    std::memcpy(camera.view_projection, view_projection, sizeof camera.view_projection);
    std::memcpy(camera.viewport, viewport, sizeof camera.viewport);
    camera.jitter[0] = jitter[0];
    camera.jitter[1] = jitter[1];
    camera.indices = indices;
    camera.valid = true;
}

// Row-major 4x4 inverse; false for a singular or non-finite matrix.
inline bool recomp_motion_invert(const float m[16], float out[16])
{
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
        m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
        m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
        m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
        m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
        m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
        m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
        m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
        m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
        m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
        m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
        m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
        m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
        m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
        m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
        m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
        m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!std::isfinite(det) || std::fabs(det) < 1.0e-30) return false;
    for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(inv[i] / det);
    return true;
}

/* The reprojection pass's constants: this frame's clip-to-world, last
   frame's world-to-clip, both viewports, this frame's depth range and jitter,
   then whether there is motion at all. */
struct RecompMotionConstants {
    float inverse[16];
    float previous[16];
    float viewport[4];
    float previous_viewport[4];
    float depth[4];   // min and max depth, jitter x and y in host pixels
    float params[4];  // 1 when the motion is valid, else every vector is zero
};

inline RecompMotionConstants recomp_motion_constants(const RecompMotionCamera &current,
    const RecompMotionCamera &previous)
{
    RecompMotionConstants constants{};
    if (!current.valid || !previous.valid ||
        !recomp_motion_invert(current.view_projection, constants.inverse))
        return constants;
    std::memcpy(constants.previous, previous.view_projection, sizeof constants.previous);
    std::memcpy(constants.viewport, current.viewport, sizeof constants.viewport);
    std::memcpy(constants.previous_viewport, previous.viewport, sizeof constants.previous_viewport);
    constants.depth[0] = current.viewport[4];
    constants.depth[1] = current.viewport[5];
    constants.depth[2] = current.jitter[0];
    constants.depth[3] = current.jitter[1];
    constants.params[0] = 1.0f;
    return constants;
}

// An R16G16_FLOAT texel's half, for the presenters' test probes.
inline float recomp_motion_half(uint16_t half)
{
    const unsigned exponent = half >> 10 & 31u, mantissa = half & 1023u;
    const float value = exponent == 0u ? std::ldexp(static_cast<float>(mantissa), -24)
        : exponent == 31u ? INFINITY
        : std::ldexp(static_cast<float>(mantissa + 1024u), static_cast<int>(exponent) - 25);
    return half & 0x8000u ? -value : value;
}

/* HLSL. The presenter declares recompMotionDepthAt(int2), which loads the main
   depth at a host pixel (sample 0 under MSAA), and for the debug pass
   recompMotionAt(int2), which loads a vector. */
#define RECOMP_MOTION_FIELDS \
    "row_major float4x4 motion_inverse; row_major float4x4 motion_previous; float4 motion_viewport; " \
    "float4 motion_previous_viewport; float4 motion_depth; float4 motion_params;"

#define RECOMP_MOTION_HLSL \
    "float2 recompMotion(float4 position) {\n" \
    " if (motion_params.x < 0.5) return float2(0, 0);\n" \
    " float2 pixel = position.xy - motion_depth.zw;\n" \
    " float d = recompMotionDepthAt(int2(position.xy));\n" \
    " float2 ndc = (pixel - motion_viewport.xy) / motion_viewport.zw * float2(2, -2) + float2(-1, 1);\n" \
    " float z = (d - motion_depth.x) / max(motion_depth.y - motion_depth.x, 1.0e-6);\n" \
    " float4 world = mul(float4(ndc, z, 1), motion_inverse);\n" \
    " if (abs(world.w) < 1.0e-12) return float2(0, 0);\n" \
    " float4 clip = mul(world / world.w, motion_previous);\n" \
    " if (clip.w <= 1.0e-6) return float2(0, 0);\n" \
    " float2 previous = motion_previous_viewport.xy +\n" \
    "  (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * motion_previous_viewport.zw;\n" \
    " return previous - pixel;\n" \
    "}\n"

#define RECOMP_MOTION_DEBUG_HLSL \
    "float4 recompMotionDebug(float4 position) {\n" \
    " float2 v = recompMotionAt(int2(position.xy));\n" \
    " float amount = saturate(length(v) / 16.0);\n" \
    " float angle = atan2(v.y, amount > 0.0 ? v.x : 1.0);  // fxc's atan2(0, 0) is NaN\n" \
    " float3 hue = 0.5 + 0.5 * cos(angle + float3(0.0, 2.0944, 4.1888));\n" \
    " return float4(lerp(float3(0.5, 0.5, 0.5), hue, amount), 0.75);\n" \
    "}\n"

/* A 3D draw into the main target and its depth, outside a visibility test:
   the scene, including its blended effects, which an upscaler resolves too. */
inline bool recompD3dMotionJitters(
    bool jitter_enabled,
    bool visibility_open,
    const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    return jitter_enabled && !visibility_open && !draw.target.offscreen &&
        !draw.target.no_depth && !draw.target.custom_depth && !layout.pretransformed &&
        (draw.has_transform || draw.program_count != 0u) && draw.depth.depth_test_enable;
}

template <typename RunMotionFn>
inline void recompD3dMotionDrawBoundary(
    bool vectors_enabled,
    bool &motion_scene,
    bool motion_done,
    RecompMotionCamera &motion_camera,
    const float motion_jitter[2],
    uint32_t main_width,
    uint32_t main_height,
    uint32_t guest_width,
    uint32_t guest_height,
    const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout,
    RunMotionFn &&run_motion)
{
    if (!vectors_enabled) return;
    if (recompD3dAoSceneDraw(draw, layout)) {
        motion_scene = true;
        if (!draw.has_transform || draw.program_count != 0u) return;
        /* The camera's viewport in host pixels of the main target, which may
           not be bound yet, so its scale comes from its size. */
        const float width = static_cast<float>(main_width);
        const float height = static_cast<float>(main_height);
        float viewport[6] = {0.0f, 0.0f, width, height, 0.0f, 1.0f};
        if (draw.viewport[2] > 0.0f && guest_width != 0u && guest_height != 0u) {
            const float scale_x = width / guest_width;
            const float scale_y = height / guest_height;
            viewport[0] = draw.viewport[0] * scale_x;
            viewport[1] = draw.viewport[1] * scale_y;
            viewport[2] = draw.viewport[2] * scale_x;
            viewport[3] = draw.viewport[3] * scale_y;
            viewport[4] = draw.viewport[4];
            viewport[5] = draw.viewport[5];
        }
        recomp_motion_offer_camera(motion_camera, draw.view_projection, viewport,
            motion_jitter, draw.index_count != 0u ? draw.index_count : draw.vertex_count);
    } else if (motion_scene && !motion_done && !draw.target.offscreen &&
        layout.pretransformed) {
        run_motion();
    }
}

#endif
