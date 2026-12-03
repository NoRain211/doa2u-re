// SPDX-License-Identifier: GPL-3.0-or-later
/* Screen-space ambient occlusion, opt-in as RECOMP_D3D_AO. Both presenters
   run it once per frame after the depth-written 3D scene, before the first
   other draw into the main target (a 2D layer or a blended 3D effect), so
   what is drawn after it keeps the pixels the game wrote. In a fight that is
   the stage's blended layer, so the fighters drawn after it keep the game's
   own shading. A lit draw (the directional light the fighters use) does not
   start the scene, so a frame of only lit 3D gets no occlusion. The occlusion pass reconstructs view
   space from the main depth buffer and the projection the scene drew with,
   sums a normal-oriented hemisphere over a rotated 12-tap disk, and the blur
   pass keeps it to surfaces at the same depth. The result multiplies the main
   target's RGB. */
#ifndef DOA2U_RECOMP_D3D_AO_H
#define DOA2U_RECOMP_D3D_AO_H

#include "d3d_presenter_common.h"

#include <cmath>
#include <cstdint>
#include <cstring>

/* HLSL for the four passes (occlusion, horizontal blur, vertical blur, apply).
   The presenter declares ao_depth (the main depth buffer's sampleable view)
   and ao_value (the half-resolution R16G16_FLOAT (ao, linear_z) target);
   recompAoDepthAt and recompAoSampleAt load a texel of each. Depth is loaded
   with sample 0 under RECOMP_AO_MSAA. */
#define RECOMP_AO_FIELDS "float4 ao_proj; float4 ao_params; float4 ao_screen; float4 ao_blur_step;"

#define RECOMP_AO_DEPTH_HLSL \
    "float recompAoDepthAt(int2 p) {\n" \
    "#ifdef RECOMP_AO_MSAA\n" \
    " return ao_depth.Load(p, 0).x;\n" \
    "#elif defined(RECOMP_AO_REVERSED_DEPTH)\n" \
    " return 1.0 - ao_depth.Load(int3(p, 0)).x;\n" \
    "#else\n" \
    " return ao_depth.Load(int3(p, 0)).x;\n" \
    "#endif\n" \
    "}\n"

/* The sample disk: direction and distance, rotated per pixel so neighbouring
   pixels see different taps without a temporal noise pattern. */
#define RECOMP_AO_KERNEL_HLSL \
    "static const float2 kAoSamples[12] = {\n" \
    " {0.2041, 0.0000}, {-0.2607, 0.2388}, {0.0399, -0.4547}, {0.3286, 0.4286},\n" \
    " {-0.6030, -0.1067}, {0.5712, -0.3634}, {-0.1911, 0.7107}, {-0.3644, -0.7016},\n" \
    " {0.7906, 0.2887}, {-0.8224, 0.3395}, {0.3965, -0.8472}, {0.2930, 0.9341}};\n"

/* ao_proj holds 1/P00, 1/P11, P22 and 1/P32 of the row-vector projection, so
   1/z = (d - P22) / P32. The radius follows each pixel's distance, which
   keeps the picture the same at any output resolution. */
#define RECOMP_AO_COMMON_HLSL RECOMP_AO_DEPTH_HLSL RECOMP_AO_KERNEL_HLSL \
    "float3 recompAoPosition(int2 p) {\n" \
    " float invz = (recompAoDepthAt(p) - ao_proj.z) * ao_proj.w;\n" \
    " float z = 1.0 / max(invz, 1.0e-6);\n" \
    " float2 uv = (float2(p) + 0.5) / ao_screen.xy;\n" \
    " return float3((uv.x * 2.0 - 1.0) * z * ao_proj.x, (1.0 - uv.y * 2.0) * z * ao_proj.y, z);\n" \
    "}\n"

#define RECOMP_AO_OCCLUSION_HLSL \
    "float4 recompAoOcclusion(float4 position) {\n" \
    " int2 c = int2(position.xy);\n" \
    " int2 full = int2(ao_screen.xy);\n" \
    " int2 p = clamp(c * 2, int2(0, 0), full - 1);\n" \
    " if (recompAoDepthAt(p) >= 0.9999) return float4(1.0, 0.0, 0.0, 1.0);\n" \
    " float3 P = recompAoPosition(p);\n" \
    " float3 dx = recompAoPosition(clamp(p + int2(2, 0), int2(0, 0), full - 1)) - P;\n" \
    " float3 dy = recompAoPosition(clamp(p + int2(0, 2), int2(0, 0), full - 1)) - P;\n" \
    " float3 n = cross(dx, dy);\n" \
    " float len = length(n);\n" \
    " float ao = 1.0;\n" \
    " if (len > 1.0e-7) {\n" \
    "  n /= len;\n" \
    "  if (dot(n, P) > 0.0) n = -n;\n" \
    "  float world = clamp(P.z * ao_params.x, 0.03, 2.0);\n" \
    "  float pixels = clamp(world * (ao_screen.y * 0.5) / (ao_proj.y * max(P.z, 1.0e-3)), 2.0, 64.0);\n" \
    "  float angle = frac(sin(dot(float2(c), float2(12.9898, 78.233))) * 43758.5453) * 6.2831853;\n" \
    "  float co = cos(angle), si = sin(angle);\n" \
    "  float occ = 0.0;\n" \
    "  [unroll] for (int i = 0; i < 12; ++i) {\n" \
    "   float2 o = float2(kAoSamples[i].x * co - kAoSamples[i].y * si,\n" \
    "    kAoSamples[i].x * si + kAoSamples[i].y * co) * pixels;\n" \
    "   float3 v = recompAoPosition(clamp(p + int2(floor(o)), int2(0, 0), full - 1)) - P;\n" \
    "   float d2 = dot(v, v);\n" \
    "   if (d2 > 1.0e-8 && d2 < world * world)\n" \
    "    occ += saturate((dot(n, v) * rsqrt(d2) - ao_params.z) / (1.0 - ao_params.z)) * (1.0 - d2 / (world * world));\n" \
    "  }\n" \
    "  ao = saturate(1.0 - ao_params.y * occ * (1.0 / 12.0));\n" \
    " }\n" \
    " return float4(ao, min(P.z, 65000.0), 0.0, 1.0); }\n"

/* Half-res linear view depth, one texel per full-res pixel c * 2; sky is 0. The
   65000 cap keeps it in R16_FLOAT. */
#define RECOMP_AO_LINEAR_Z_HLSL \
    "float recompAoLinearZ(float4 position) {\n" \
    " int2 c = int2(position.xy);\n" \
    " int2 full = int2(ao_screen.xy);\n" \
    " int2 p = clamp(c * 2, int2(0, 0), full - 1);\n" \
    " float d = recompAoDepthAt(p);\n" \
    " if (d >= 0.9999) return 0.0;\n" \
    " float invz = (d - ao_proj.z) * ao_proj.w;\n" \
    " return min(1.0 / max(invz, 1.0e-6), 65000.0); }\n"

/* recompAoOcclusion over the half-res linear depth. The backend defines
   recompAoLinearZAt(int2) for its R16_FLOAT texture and includes RECOMP_AO_KERNEL_HLSL.
   Neighbours next to sky take the sky depth for normals and are skipped as taps. */
#define RECOMP_AO_HALF_OCCLUSION_HLSL \
    "float3 recompAoHalfPosition(int2 c, float z) {\n" \
    " int2 p = clamp(c * 2, int2(0, 0), int2(ao_screen.xy) - 1);\n" \
    " float2 uv = (float2(p) + 0.5) / ao_screen.xy;\n" \
    " return float3((uv.x * 2.0 - 1.0) * z * ao_proj.x, (1.0 - uv.y * 2.0) * z * ao_proj.y, z);\n" \
    "}\n" \
    "float4 recompAoHalfOcclusion(float4 position) {\n" \
    " int2 c = int2(position.xy);\n" \
    " int2 half_size = int2(ao_screen.zw);\n" \
    " float zc = recompAoLinearZAt(c);\n" \
    " if (zc <= 0.0) return float4(1.0, 0.0, 0.0, 1.0);\n" \
    " float sky_z = 1.0 / max((1.0 - ao_proj.z) * ao_proj.w, 1.0e-6);\n" \
    " float3 P = recompAoHalfPosition(c, zc);\n" \
    " int2 xq = clamp(c + int2(1, 0), int2(0, 0), half_size - 1);\n" \
    " int2 yq = clamp(c + int2(0, 1), int2(0, 0), half_size - 1);\n" \
    " float zx = recompAoLinearZAt(xq);\n" \
    " float zy = recompAoLinearZAt(yq);\n" \
    " float3 dx = recompAoHalfPosition(xq, zx > 0.0 ? zx : sky_z) - P;\n" \
    " float3 dy = recompAoHalfPosition(yq, zy > 0.0 ? zy : sky_z) - P;\n" \
    " float3 n = cross(dx, dy);\n" \
    " float len = length(n);\n" \
    " float ao = 1.0;\n" \
    " if (len > 1.0e-7) {\n" \
    "  n /= len;\n" \
    "  if (dot(n, P) > 0.0) n = -n;\n" \
    "  float world = clamp(P.z * ao_params.x, 0.03, 2.0);\n" \
    "  float pixels = clamp(world * (ao_screen.y * 0.5) / (ao_proj.y * max(P.z, 1.0e-3)), 2.0, 64.0);\n" \
    "  float radius = pixels * 0.5;\n" \
    "  float angle = frac(sin(dot(float2(c), float2(12.9898, 78.233))) * 43758.5453) * 6.2831853;\n" \
    "  float co = cos(angle), si = sin(angle);\n" \
    "  float occ = 0.0;\n" \
    "  [unroll] for (int i = 0; i < 12; ++i) {\n" \
    "   float2 o = float2(kAoSamples[i].x * co - kAoSamples[i].y * si,\n" \
    "    kAoSamples[i].x * si + kAoSamples[i].y * co) * radius;\n" \
    "   int2 q = clamp(c + int2(floor(o)), int2(0, 0), half_size - 1);\n" \
    "   float zq = recompAoLinearZAt(q);\n" \
    "   if (zq <= 0.0) continue;\n" \
    "   float3 v = recompAoHalfPosition(q, zq) - P;\n" \
    "   float d2 = dot(v, v);\n" \
    "   if (d2 > 1.0e-8 && d2 < world * world)\n" \
    "    occ += saturate((dot(n, v) * rsqrt(d2) - ao_params.z) / (1.0 - ao_params.z)) * (1.0 - d2 / (world * world));\n" \
    "  }\n" \
    "  ao = saturate(1.0 - ao_params.y * occ * (1.0 / 12.0));\n" \
    " }\n" \
    " return float4(ao, zc, 0.0, 1.0); }\n"

/* Separable 5-tap bilateral pass over half-res (ao, linear_z). Runs horizontal
   then vertical with ao_blur_step set to (1, 0) then (0, 1); sky (z <= 0) stays 1. */
#define RECOMP_AO_BLUR_HLSL \
    "float4 recompAoBlur(float4 position) {\n" \
    " int2 c = int2(position.xy);\n" \
    " int2 half_size = int2(ao_screen.zw);\n" \
    " float2 center = recompAoSampleAt(c);\n" \
    " float zc = center.y;\n" \
    " if (zc <= 0.0) return float4(1.0, 0.0, 0.0, 1.0);\n" \
    " int2 dir = int2(ao_blur_step.xy);\n" \
    " float sum = 0.0, weight = 0.0;\n" \
    " [unroll] for (int i = -2; i <= 2; ++i) {\n" \
    "  int2 q = clamp(c + dir * i, int2(0, 0), half_size - 1);\n" \
    "  float2 s = recompAoSampleAt(q);\n" \
    "  if (s.y > 0.0) {\n" \
    "   float w = exp(-float(i * i) * 0.25) / (1.0 + abs(s.y - zc) / max(zc * 0.02, 1.0e-4));\n" \
    "   sum += s.x * w;\n" \
    "   weight += w;\n" \
    "  }\n" \
    " }\n" \
    " float ao = weight > 0.0 ? sum / weight : center.x;\n" \
    " return float4(ao, zc, 0.0, 1.0); }\n"

#define RECOMP_AO_APPLY_HLSL \
    "float4 recompAoApply(float2 uv) {\n" \
    " float ao = ao_value.Sample(ao_sampler, uv).r;\n" \
    " return float4(ao, ao, ao, 1.0); }\n"

/* The passes' constants. SDL_GPU's Vulkan backend binds only 4 KiB of a
   uniform buffer, and this stays far below that. */
struct RecompAoConstants {
    /* 1/P00, 1/P11, P22 and 1/P32 of the projection's last two rows. */
    float depth[4];
    /* Radius per view-space unit, strength, normal bias. */
    float params[4];
    /* Full-resolution width and height, then the occlusion target's. */
    float screen[4];
    /* 1D blur direction in half-res texels: (1, 0) horizontal, (0, 1) vertical. */
    float blur_step[4];
};

/* False when the projection cannot reconstruct view space: a matrix that
   mixes eye x/y into w, or zeros from a draw whose state was never captured. */
inline bool recomp_ao_projection(const float projection[16])
{
    const float p00 = projection[0], p11 = projection[5];
    const float p22 = projection[10], p32 = projection[14];
    if (!(p00 > 0.0f) || !(p11 > 0.0f) || !(p22 >= 1.0f) || !(p32 < 0.0f)) return false;
    if (!std::isfinite(p00) || !std::isfinite(p11) || !std::isfinite(p22) || !std::isfinite(p32)) return false;
    // clip.w must be the eye depth: the fourth column is (0, 0, 1, 0).
    return std::fabs(projection[3]) <= 1.0e-4f && std::fabs(projection[7]) <= 1.0e-4f &&
        std::fabs(projection[11] - 1.0f) <= 1.0e-4f && std::fabs(projection[15]) <= 1.0e-4f;
}

inline RecompAoConstants recomp_ao_constants(const float projection[16],
    uint32_t width, uint32_t height, uint32_t occlusion_width, uint32_t occlusion_height)
{
    RecompAoConstants constants{};
    constants.depth[0] = 1.0f / projection[0];
    constants.depth[1] = 1.0f / projection[5];
    constants.depth[2] = projection[10];
    constants.depth[3] = 1.0f / projection[14];
    // A soft, subtle darkening in creases; it never reaches black.
    constants.params[0] = 0.04f;  // world radius per unit of view depth
    constants.params[1] = 1.6f;   // how much occlusion darkens
    /* Normal-facing bias against self-occlusion: neighbours rising under
       about 27 degrees are ignored, so the facets of low-polygon surfaces
       do not read as creases and smudge them. The pass rescales
       what is above it, so steep creases keep their full weight. */
    constants.params[2] = 0.45f;
    constants.screen[0] = static_cast<float>(width);
    constants.screen[1] = static_cast<float>(height);
    constants.screen[2] = static_cast<float>(occlusion_width);
    constants.screen[3] = static_cast<float>(occlusion_height);
    return constants;
}

/* RECOMP_D3D_AO: 1/true/on/yes turns it on; unset or 0/false/off/no leaves it off. */
inline bool recomp_ao_env_enabled()
{
    return recompD3dEnvFlag("RECOMP_D3D_AO", false);
}

/* A draw that writes the scene's depth into the main target is the scene the
   occlusion covers. Everything else that follows one, before the frame ends,
   is a layer the game drew on top: run the pass before it so the HUD, menus,
   fonts and full-screen effects keep their pixels. In a fight the stage's
   blended layer comes first, and the fighters drawn after it keep theirs. */
inline bool recompD3dAoSceneDraw(
    const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout)
{
    return !draw.target.offscreen && !draw.target.no_depth && !draw.target.custom_depth &&
        !layout.pretransformed &&
        (draw.has_transform || draw.program_count != 0u) &&
        draw.depth.depth_test_enable && draw.depth.depth_write_enable;
}

template <typename RunAoFn>
inline void recompD3dAoDrawBoundary(
    bool ao_enabled,
    bool &ao_scene,
    bool ao_done,
    float ao_projection[16],
    const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout,
    RunAoFn &&run_ao)
{
    if (!ao_enabled) return;
    if (recompD3dAoSceneDraw(draw, layout)) {
        /* Stages are prelit; the fighters are lit, so a character on its own,
           as in the character select portrait, is no scene. */
        if (draw.directional.enabled) return;
        ao_scene = true;
        std::memcpy(ao_projection, draw.projection, 16u * sizeof(float));
    } else if (ao_scene && !ao_done && !draw.target.offscreen) {
        run_ao();
    }
}

#endif
