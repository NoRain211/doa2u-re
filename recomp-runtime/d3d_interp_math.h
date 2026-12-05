// SPDX-License-Identifier: GPL-3.0-or-later
/* Stateless math, vertex and programmable-shader primitives for native
   120/180/240 fps presenter-side frame interpolation (d3d_interp.h). */
#ifndef DOA2U_RECOMP_D3D_INTERP_MATH_H
#define DOA2U_RECOMP_D3D_INTERP_MATH_H

#include "d3d_presenter.h"

#include <cstdint>

struct RecompInterpSettings {
    uint32_t target_fps = 60u;
    uint32_t subframes = 1u;
};

RecompInterpSettings recomp_interp_env();
RecompInterpSettings recomp_interp_parse_fps(const char *value);
RecompInterpSettings recomp_interp_settings_for_fps(uint32_t fps);
// Active runtime interpolation setting: recomp_d3d_presenter_set_fps if set, else RECOMP_D3D_FPS.
RecompInterpSettings recomp_interp_current();
// Publishes the latest measured display FPS for recomp_d3d_presenter_output_fps().
void recomp_interp_publish_output_fps(uint32_t fps);

struct RecompInterpTrs {
    float pos[3];
    float quat[4];   // (x, y, z, w), unit length
    float scale[3];  // scale[0] carries negative sign for reflections
    bool valid;
};

// Cut / jump thresholds shared by matrix, shader and vertex interpolation.
constexpr float kRecompInterpWorldPosCut = 2.0f;       // >2 units in 1/60s = teleport
constexpr float kRecompInterpCameraPosCut = 3.5f;      // >3.5 world units in 1/60s = camera cut
constexpr float kRecompInterpMaxVertexJump = 1.0f;     // >1.0 local unit in 1/60s = particle wrap
constexpr float kRecompInterpMaxUiJumpPx = 160.0f;     // >160 logical px in 1/60s = menu switch

// Decomposes a row-vector 4x4 affine matrix with orthogonal (or mirrored) basis.
bool recomp_interp_decompose_world(const float m[16], RecompInterpTrs &out);
// Recomposes a row-vector 4x4 matrix from TRS.
void recomp_interp_compose_world(const RecompInterpTrs &trs, float out[16]);
// Row-major 4x4 matrix inverse (delegates to canonical recomp_motion_invert).
bool recomp_interp_invert4(const float m[16], float out[16]);
// Row-major 4x4 multiply: out = left * right (safe if out aliases left or right).
void recomp_interp_mul4(const float left[16], const float right[16], float out[16]);

// TRS-interpolates a rigid/bone world matrix; returns false (snapped to curr) on cut/teleport.
bool recomp_interp_world_matrix(const float prev[16], const float curr[16],
    float alpha, float pos_cut, float out[16]);

// Interpolates a world-to-camera view matrix (in world eye/orientation space) and projection.
// Returns false (snapped to curr) when a camera cut (position, rotation, reflection or FOV jump) occurs.
bool recomp_interp_camera(const float prev_view[16], const float prev_proj[16],
    const float curr_view[16], const float curr_proj[16], float alpha,
    float out_view[16], float out_proj[16]);

// Interpolates CPU-deformed fixed-topology 3D vertex positions (and normals when present).
// Returns false if >25% of vertices jumped past max_jump (e.g., particle ring wrap) or layout invalid.
bool recomp_interp_vertices(const void *prev_bytes, const void *curr_bytes,
    uint32_t fvf, uint32_t vertex_count, uint32_t vertex_stride,
    float alpha, float max_jump, void *out_bytes);

// Interpolates screen-space (x, y) positions of a matched pretransformed 2D UI quad/sprite.
// Leaves z, rhw, colors and UVs at curr. Returns false if any vertex jumps past max_jump_px.
bool recomp_interp_ui_vertices(const void *prev_bytes, const void *curr_bytes,
    uint32_t fvf, uint32_t vertex_count, uint32_t vertex_stride,
    float alpha, float max_jump_px, void *out_bytes);

// Structural classification of DOA2U's six boot programmable vertex shaders.
enum class RecompInterpProgramKind : uint8_t {
    NONE = 0,
    WVP_96,             // vc[96..99]=WVP^T (8/14/30-ins boot programs)
    WORLD_100_VP_96,    // vc[100..103]=World^T, vc[96..99]=VP^T, vc[113].xyz=eye (26/28-ins water/bump)
    WORLD3X4_96_VP_100, // vc[96..98]=World3x4^T, vc[100..103]=VP^T, vc[104..107]=TexProj^T (17-ins)
};

struct RecompInterpProgramLayout {
    RecompInterpProgramKind kind = RecompInterpProgramKind::NONE;
    bool has_texproj_100 = false;
    bool has_texproj_104 = false;
    bool has_texproj_116 = false;
    bool has_rot3x3_100 = false;
    bool has_eye_113 = false;
};

RecompInterpProgramLayout recomp_interp_classify_program(const RecompD3dPresenterDrawCommand &draw);

// Interpolates constant registers (vc[96..119]) of a classified programmable vertex shader draw.
// prev_c96_119 may be null for unmatched draws (camera-only interpolation); prev_proj must be non-null.
// Writes modified constants into out_program (pre-copied from *curr.program) and updates out.projection.
// Returns true when constants were interpolated, setting world_ok=false if the object world snapped.
bool recomp_interp_program_constants(const RecompInterpProgramLayout &layout,
    const float (*prev_c96_119)[4], const float *prev_view, const float *prev_proj,
    const RecompD3dPresenterDrawCommand &curr, float alpha,
    RecompD3dVertexProgram &out_program, RecompD3dPresenterDrawCommand &out, bool &world_ok);

#endif
