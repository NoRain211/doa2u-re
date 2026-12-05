// SPDX-License-Identifier: GPL-3.0-or-later
/* Screen-space ambient occlusion, opt-in as RECOMP_D3D_AO. Both presenters
   run it once per frame after the depth-written 3D scene, before the first
   other draw into the main target (a 2D layer or a blended 3D effect), so
   what is drawn after it keeps the pixels the game wrote. In a fight that is
   the stage's blended layer, so the fighters drawn after it keep the game's
   own shading. A lit draw (the directional light the fighters use) does not
   start the scene, so a frame of only lit 3D gets no occlusion. The occlusion pass reconstructs view
   space from the main depth buffer and the projection the scene drew with,
   sums a normal-oriented hemisphere over a rotated 12-tap disk, attenuates the
   result by the scene's table fog so atmospheric fog is not darkened, and the
   blur pass keeps it to surfaces at the same depth. The result multiplies the
   main target's RGB. */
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
#define RECOMP_AO_FIELDS \
    "float4 ao_proj; float4 ao_params; float4 ao_screen; float4 ao_blur_step; float4 ao_fog; float4 ao_fog_depth;" \
    " float4 ao_depth_map;"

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

/* Downscaled linear view depth, one texel per AO grid cell; sky is 0.
   ao_proj holds 1/P00, 1/P11, P22 and 1/P32 of the row-vector projection, so
   1/z = (d - P22) / P32. The 65000 cap keeps it in R16_FLOAT. ao_depth_map
   maps a cell to its ao_depth texel (recomp_ao_depth_source). */
#define RECOMP_AO_DEPTH_TEXEL_HLSL \
    "int2 recompAoDepthTexel(int2 c) {\n" \
    " return min(int2(float2(c) * ao_depth_map.xy), int2(ao_depth_map.zw) - 1); }\n"
#define RECOMP_AO_LINEAR_Z_HLSL RECOMP_AO_DEPTH_TEXEL_HLSL \
    "float recompAoLinearZ(float4 position) {\n" \
    " float d = recompAoDepthAt(recompAoDepthTexel(int2(position.xy)));\n" \
    " if (d >= 0.9999) return 0.0;\n" \
    " float invz = (d - ao_proj.z) * ao_proj.w;\n" \
    " return min(1.0 / max(invz, 1.0e-6), 65000.0); }\n"

/* recompAoHalfOcclusion over the downscaled linear depth. The backend defines
   recompAoLinearZAt(int2) for its R16_FLOAT texture and includes RECOMP_AO_KERNEL_HLSL.
   Neighbours next to sky take the sky depth for normals and are skipped as taps.
   A cell sits at the centre of the depth texel recompAoLinearZ read for it. */
#define RECOMP_AO_HALF_OCCLUSION_HLSL RECOMP_AO_DEPTH_TEXEL_HLSL \
    "float3 recompAoHalfPosition(int2 c, float z) {\n" \
    " float2 uv = (float2(recompAoDepthTexel(c)) + 0.5) / ao_depth_map.zw;\n" \
    " return float3((uv.x * 2.0 - 1.0) * z * ao_proj.x, (1.0 - uv.y * 2.0) * z * ao_proj.y, z);\n" \
    "}\n" \
    "float recompAoFogFactor(float z) {\n" \
    " if (ao_fog.x < 0.5) return 1.0;\n" \
    " float d = max(z * ao_fog.w + ao_fog_depth.x, 0.0);\n" \
    " float f = ao_fog.x < 1.5 ? (ao_fog.y - d) * ao_fog.z\n" \
    "  : ao_fog.x < 2.5 ? exp(-d * ao_fog.y) : exp(-d * d * ao_fog.y * ao_fog.y);\n" \
    " return saturate(f);\n" \
    "}\n" \
    "float4 recompAoHalfOcclusion(float4 position) {\n" \
    " int2 c = int2(position.xy);\n" \
    " int2 half_size = int2(ao_screen.zw);\n" \
    " float zc = recompAoLinearZAt(c);\n" \
    " if (zc <= 0.0) return float4(1.0, 0.0, 0.0, 1.0);\n" \
    " float sky_z = 1.0 / max((1.0 - ao_proj.z) * ao_proj.w, 1.0e-6);\n" \
    " float3 P = recompAoHalfPosition(c, zc);\n" \
    " float world = clamp(P.z * ao_params.x, 0.03, 2.0);\n" \
    " int2 xl = clamp(c - int2(1, 0), int2(0, 0), half_size - 1);\n" \
    " int2 xr = clamp(c + int2(1, 0), int2(0, 0), half_size - 1);\n" \
    " int2 yu = clamp(c - int2(0, 1), int2(0, 0), half_size - 1);\n" \
    " int2 yd = clamp(c + int2(0, 1), int2(0, 0), half_size - 1);\n" \
    " float zxl = recompAoLinearZAt(xl), zxr = recompAoLinearZAt(xr);\n" \
    " float zyu = recompAoLinearZAt(yu), zyd = recompAoLinearZAt(yd);\n" \
    " float3 dxl = P - recompAoHalfPosition(xl, zxl > 0.0 ? zxl : sky_z);\n" \
    " float3 dxr = recompAoHalfPosition(xr, zxr > 0.0 ? zxr : sky_z) - P;\n" \
    " float3 dyu = P - recompAoHalfPosition(yu, zyu > 0.0 ? zyu : sky_z);\n" \
    " float3 dyd = recompAoHalfPosition(yd, zyd > 0.0 ? zyd : sky_z) - P;\n" \
    " float jump = P.z * 0.25;\n" \
    " float3 dx = (c.x > 0 && (c.x == half_size.x - 1 || ((zxr <= 0.0 || abs(dxr.z) > jump) && abs(dxl.z) < abs(dxr.z)))) ? dxl : dxr;\n" \
    " float3 dy = (c.y > 0 && (c.y == half_size.y - 1 || ((zyd <= 0.0 || abs(dyd.z) > jump) && abs(dyu.z) < abs(dyd.z)))) ? dyu : dyd;\n" \
    " float3 n = cross(dx, dy);\n" \
    " float len = length(n);\n" \
    " float ao = 1.0;\n" \
    " if (len > 1.0e-7) {\n" \
    "  n /= len;\n" \
    "  if (dot(n, P) > 0.0) n = -n;\n" \
    "  float pixels = clamp(world * (ao_screen.y * 0.5) / (ao_proj.y * max(P.z, 1.0e-3)), 2.0, 64.0);\n" \
    "  float radius = max(pixels * (ao_screen.w / ao_screen.y), 1.5);\n" \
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
    "  ao = lerp(1.0, ao, recompAoFogFactor(zc));\n" \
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
    " if (ao >= 0.9999) discard;\n" \
    " return float4(ao, ao, ao, 1.0); }\n"

/* Table fog captured from the scene's fixed-function draws so AO fades with
   atmospheric fog instead of darkening fogged bright surfaces (issue #433).
   This is an intentional per-frame heuristic: reset on main-target clear and
   present, and updated only by fogged prelit draws (`fog_mode != 0`) so an
   unfogged skybox or prop draw in the same opaque pass does not wipe out the
   stage's atmospheric fog attenuation. */
struct RecompAoFog {
    uint32_t mode = 0u;
    float start = 0.0f;
    float end = 0.0f;
    float density = 0.0f;
    float depth[2]{1.0f, 0.0f};
};

/* The passes' constants. SDL_GPU's Vulkan backend binds only 4 KiB of a
   uniform buffer, and this stays far below that. */
struct RecompAoConstants {
    /* 1/P00, 1/P11, P22 and 1/P32 of the projection's last two rows. */
    float depth[4];
    /* Radius per view-space unit, strength, normal bias; w unused. */
    float params[4];
    /* Full-resolution width and height, then the occlusion target's. */
    float screen[4];
    /* 1D blur direction in half-res texels: (1, 0) horizontal, (0, 1) vertical. */
    float blur_step[4];
    /* Scene table fog (d3d_draw_shader.cpp): x mode (0 off, 1 linear, 2 exp,
       3 exp2), y end or density, z 1/(end - start), w fog_depth[0]. */
    float fog[4];
    /* x fog_depth[1]; yzw unused. */
    float fog_depth[4];
    /* The depth texture's texels per occlusion cell, then its size. */
    float depth_map[4];
};

/* Caps the AO working target so 4K doesn't run 16-tap occlusion + bilateral
   blur over 1.55M pixels. Up through 1440p this stays exact half-res; above
   1500p (e.g. 4K 2880x2160) it steps to quarter-res (720x540), matching 1080p
   AO density while cutting AO shader work by ~4x. */
inline void recomp_ao_target_size(uint32_t main_width, uint32_t main_height,
    uint32_t &ao_width, uint32_t &ao_height)
{
    const uint32_t div = main_height > 1500u ? 4u : 2u;
    ao_width = (main_width + div - 1u) / div;
    ao_height = (main_height + div - 1u) / div;
}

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

/* The depth the occlusion reads: depth_width by depth_height texels over the
   occlusion target. The full-resolution depth is the default; the SDL_GPU
   depth replay rasterizes it at the occlusion size, one texel per cell. */
inline void recomp_ao_depth_source(RecompAoConstants &constants, uint32_t depth_width, uint32_t depth_height)
{
    constants.depth_map[0] = static_cast<float>(depth_width) / constants.screen[2];
    constants.depth_map[1] = static_cast<float>(depth_height) / constants.screen[3];
    constants.depth_map[2] = static_cast<float>(depth_width);
    constants.depth_map[3] = static_cast<float>(depth_height);
}

inline RecompAoConstants recomp_ao_constants(const float projection[16],
    uint32_t width, uint32_t height, uint32_t occlusion_width, uint32_t occlusion_height,
    const RecompAoFog &fog = {})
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
    recomp_ao_depth_source(constants, width, height);
    if (fog.mode == 1u && std::isfinite(fog.start) && std::isfinite(fog.end) &&
        fog.end != fog.start && std::isfinite(fog.depth[0]) && std::isfinite(fog.depth[1])) {
        constants.fog[0] = 1.0f;
        constants.fog[1] = fog.end;
        constants.fog[2] = 1.0f / (fog.end - fog.start);
        constants.fog[3] = fog.depth[0];
        constants.fog_depth[0] = fog.depth[1];
    } else if ((fog.mode == 2u || fog.mode == 3u) && std::isfinite(fog.density) &&
        fog.density >= 0.0f && std::isfinite(fog.depth[0]) && std::isfinite(fog.depth[1])) {
        constants.fog[0] = static_cast<float>(fog.mode);
        constants.fog[1] = fog.density;
        constants.fog[3] = fog.depth[0];
        constants.fog_depth[0] = fog.depth[1];
    }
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
    RecompAoFog &ao_fog,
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
        /* Keep the frame's last fogged prelit draw rather than clearing on
           unfogged skybox/prop draws submitted in the same opaque pass; both
           presenters reset ao_fog on main-target clear and present. */
        if (!ao_done && draw.fog_mode != 0u && draw.program_count == 0u) {
            ao_fog.mode = draw.fog_mode;
            ao_fog.start = draw.fog_start;
            ao_fog.end = draw.fog_end;
            ao_fog.density = draw.fog_density;
            ao_fog.depth[0] = draw.fog_depth[0];
            ao_fog.depth[1] = draw.fog_depth[1];
        }
    } else if (ao_scene && !ao_done && !draw.target.offscreen) {
        run_ao();
    }
}

#endif
