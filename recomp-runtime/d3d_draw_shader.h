#ifndef DOA2U_RECOMP_D3D_DRAW_SHADER_H
#define DOA2U_RECOMP_D3D_DRAW_SHADER_H

#include "d3d_draw_model.h"
#include "d3d_presenter.h"

#include <cstdint>
#include <string>

/* The draw shader and its constant buffer, shared by the Direct3D 11 and
   SDL_GPU presenters. Both compile the same HLSL: D3D11 with D3DCompile, the
   SDL_GPU presenter through SPIR-V (d3d_shader_compiler.h). */

/* Split into four constant buffers so 2D/unlit draws only upload the small
   core block (656 B) and shader stages bind only what they read:
     b0 Transform         (164 floats,  656 B): WVP/blend, draw/blend/tex/filter/bump/fog/clamp/jitter
     b1 ProgramConstants  (768 floats, 3072 B): vertex program vc[192] (VS only)
     b2 LightingConstants (332 floats, 1328 B): normal/world matrices & 8 lights (VS; PS if per-pixel)
     b3 ExtraTransform    (232 floats,  928 B): reflection & projected matrices (VS/PS only when used) */
constexpr uint32_t kRecompD3dDrawCoreFloats = 164u;
constexpr uint32_t kRecompD3dDrawStyleOffset = 108u;
/* Core floats before this (wvp[4]) are read by vertex code only; every float a
   fragment shader can read is at or after it (d3d_draw_shader_test checks). */
constexpr uint32_t kRecompD3dDrawFragmentCoreOffset = 64u;
constexpr uint32_t kRecompD3dDrawProgramFloats = 192u * 4u;
constexpr uint32_t kRecompD3dDrawLightingFloats = 332u;
constexpr uint32_t kRecompD3dDrawExtraFloats = 232u;

struct RecompD3dDrawConstants {
    float core[kRecompD3dDrawCoreFloats];
    float program[kRecompD3dDrawProgramFloats];
    float lighting[kRecompD3dDrawLightingFloats];
    float extra[kRecompD3dDrawExtraFloats];
    bool has_program;
    bool has_lighting;
    bool has_pixel_lighting;
    bool has_extra_vs;
    bool has_extra_ps;
};

/* One fixed-function shader compiled at boot. output is the SDL_GPU presenter's
   DrawOutput: 0 shaded, 1 an occlusion count. depth_bias is the scaled
   receiver bias, which only a scaled target draws with; with MSAA it is built
   for the current sample count. */
struct RecompD3dBootDrawShader {
    uint32_t fvf;
    uint8_t output;
    bool depth_bias, projected_stages;
};

/* Shaders compiled at boot. The plain ones (18 FVFs) are those seen in the
   developers' logged runs plus 0x012, 0x102 and 0x204 from a player's log
   (#61). The variants are every other fixed-function key in 161 logged runs
   (demo, Story, menus, endings): Tina's ending draws 0x142 with projected
   stages, occlusion tests count 0x112 and 0x142, both also draw with the
   depth bias. Compiling them at boot keeps first use of each scene from
   stalling ~85 ms per shader. */
constexpr RecompD3dBootDrawShader kRecompD3dBootDrawShaders[] = {
    {0x012u}, {0x042u}, {0x044u}, {0x102u}, {0x104u}, {0x112u}, {0x116u}, {0x118u}, {0x11Au},
    {0x204u}, {0x142u}, {0x144u}, {0x212u}, {0x216u}, {0x21Au}, {0x242u}, {0x244u}, {0x404u},
    {0x142u, 0u, false, true}, {0x112u, 1u}, {0x142u, 1u}, {0x112u, 0u, true}, {0x142u, 0u, true}};

/* What selects one draw shader: its FVF, vertex program and variant. */
struct RecompD3dDrawShaderKey {
    uint32_t fvf;
    uint32_t program_count;
    const uint32_t (*program)[4];
    bool coverage_only;
    bool scaled_depth_bias;
    bool sample_depth_bias;
    /* Tina's ending lights; only these shaders carry the projected-stage loop. */
    bool projected_stages;
    /* False omits every discard; only a draw recomp_d3d_draw_uses_discard rejects may use it. */
    bool alpha_discard = true;
    /* True relights lit fixed-function color per pixel; see recomp_d3d_draw_per_pixel_lighting. */
    bool per_pixel_lighting = false;
};

/* Whether fixed-function lighting colours a layout's vertices (and, per
   pixel, its pixels): untransformed with a normal and no diffuse colour.
   A vertex program draws its own colour. */
inline bool recomp_d3d_draw_lit_layout(const RecompD3dVertexLayout &layout)
{
    return !layout.pretransformed && layout.normal_offset != RECOMP_D3D_FVF_ABSENT &&
        layout.diffuse_offset == RECOMP_D3D_FVF_ABSENT;
}

/* Builds the HLSL for one FVF, plus its vertex program when it has one.
   Entry points are vs_main and ps_main; an XYZ|DIFFUSE line list without a
   program also has gs_main, which widens and antialiases the lines. */
bool recomp_d3d_draw_shader_source(
    const RecompD3dDrawShaderKey &key, RecompD3dVertexLayout &layout, std::string &source);

/* The live per-pixel lighting setting, for a key's per_pixel_lighting. */
bool recomp_d3d_draw_per_pixel_lighting();

/* The bound target when a draw is recorded. */
struct RecompD3dDrawTargetState {
    /* Viewport in host target pixels: x, y, width, height, min and max depth. */
    float viewport[6];
    /* Host pixels per guest pixel of the bound target. */
    float scale_x, scale_y;
    /* Sub-pixel jitter in host pixels for a 3D scene draw (d3d_motion.h), or zero. */
    float jitter[2];
};

/* The 2D texcoord clamp box a 2D draw stays inside, or off. */
void recomp_d3d_draw_uv_clamp(const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout,
    bool texture_bound, float out[4]);

/* Fills the draw shader's split constant buffers.
   Returns false when the draw's state cannot be expressed. */
bool recomp_d3d_draw_constants(
    const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout,
    const RecompD3dDrawTargetState &target, bool texture_bound, bool scaled_depth_bias,
    RecompD3dDrawConstants &constants);

/* The host rasterizer slope factor for a guest slope-scaled bias on a target
   scaled scale_x by scale_y (RECOMP_D3D_NATIVE_DEPTH_BIAS). The host depth
   slope per pixel is the guest's divided by the scale; the larger scale never
   biases less than the guest did, so a biased receiver cannot z-fight. */
inline float recomp_d3d_native_slope_bias(float slope, float scale_x, float scale_y)
{
    return slope * (scale_x > scale_y ? scale_x : scale_y);
}

/* Whether a draw widens or antialiases an XYZ|DIFFUSE line list (gs_main). */
inline bool recomp_d3d_draw_geometry_line(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.line_antialias || draw.line_width > 1.0f;
}

/* Whether ps_main can discard for this draw. A draw that cannot may use the
   shader built with alpha_discard = false. */
inline bool recomp_d3d_draw_uses_discard(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.depth.alpha_test_enable || draw.alpha_kill || draw.reflection_alpha_kill ||
        (draw.stage1_alpha_mask && (draw.stage1_alpha_kill || draw.stage1_kill_only));
}

/* Whether a fixed-function FVF can carry directional lighting (recomp_d3d_draw_lit_layout). */
inline bool recomp_d3d_draw_fvf_supports_lighting(uint32_t fvf)
{
    RecompD3dVertexLayout layout{};
    return recomp_d3d_fvf_layout(fvf, &layout) && recomp_d3d_draw_lit_layout(layout);
}

/* Whether a draw should bind the per-pixel lighting shader variant. Unlit
   draws keep the leaner vertex-lit shader so stage geometry does not pay the
   per-pixel lighting register/VGPR cost when directional.enabled is false. */
inline bool recomp_d3d_draw_uses_per_pixel_lighting(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.program_count == 0u && draw.directional.enabled &&
        recomp_d3d_draw_fvf_supports_lighting(draw.fvf) &&
        recomp_d3d_draw_per_pixel_lighting();
}

#endif
