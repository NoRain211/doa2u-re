#ifndef RECOMP_GAME_DECOMP_H
#define RECOMP_GAME_DECOMP_H

#include "runtime.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* g_matrix_current: the renderer's current 4x4 row-major transform matrix. */
#define RECOMP_GAME_MATRIX_CURRENT 0x00ea6080u

/* Fast-path guest RAM span lookup: uses the inlined flat RAM path when
   available and falls back to recomp_memory so watches, access logs and
   pending device writes still observe the access. */
static inline uint8_t *game_guest_memory(uint32_t address, size_t width)
{
    uint8_t *ram = recomp_memory_ram(address, width);

    return ram != NULL ? ram : recomp_memory(address, width);
}

static inline uint32_t game_guest_read_u32(uint32_t address)
{
    return *recomp_memory_u32(address);
}

static inline uint16_t game_guest_read_u16(uint32_t address)
{
    uint16_t value;

    memcpy(&value, game_guest_memory(address, sizeof value), sizeof value);
    return value;
}

static inline uint8_t game_guest_read_u8(uint32_t address)
{
    return *game_guest_memory(address, sizeof(uint8_t));
}

static inline float game_guest_read_f32(uint32_t address)
{
    float value;

    memcpy(&value, game_guest_memory(address, sizeof value), sizeof value);
    return value;
}

static inline void game_guest_write_f32(uint32_t address, float value)
{
    memcpy(game_guest_memory(address, sizeof value), &value, sizeof value);
}

/* The guest stores its floats as little-endian x86 bytes; copy a cell in and
   out of a resolved block instead of aliasing it through a float pointer. */
static inline float game_guest_float_load(const uint8_t *block, size_t index)
{
    float value;

    memcpy(&value, block + index * sizeof value, sizeof value);
    return value;
}

static inline void game_guest_float_store(
    uint8_t *block, size_t index, float value)
{
    memcpy(block + index * sizeof value, &value, sizeof value);
}

/* x87 precision control (control word bits 8-9). Under PC=3 (0x037f, the
   game's default) results stay double; under PC=0 (24-bit precision) every
   result rounds to float precision while keeping the double exponent range,
   reusing recomp_fp_round24 from runtime.h (matching RECOMP_FP_PC). */
static inline double game_x87_round(double value)
{
    if ((recomp_runtime.fpu_control_word & 0x300u) != 0u) return value;
    return recomp_fp_round24(value);
}

/* 0x283aa0: vec3 dot product. x87 multiplies and adds the three terms in
   z, y, x order, rounding each product and sum under the x87 control word. */
static inline double game_dot3(const float *a, const float *b)
{
    const double zz = game_x87_round((double)a[2] * (double)b[2]);
    const double yy = game_x87_round((double)a[1] * (double)b[1]);
    const double xx = game_x87_round((double)a[0] * (double)b[0]);

    return game_x87_round(game_x87_round(zz + yy) + xx);
}

/* 0x283ac0: cross(a, b, out) writes a x b in single precision in the guest's
   operand and store order, so aliasing out with a or b matches the original. */
static inline void game_vec3_cross(const float *a, const float *b, float *out)
{
    out[0] = b[2] * a[1] - b[1] * a[2];
    out[1] = b[0] * a[2] - a[0] * b[2];
    out[2] = a[0] * b[1] - b[0] * a[1];
}

/* 0x2842c0 / 0x284480 / 0x636d0: transforms xyz by a row-major 4x4 matrix
   into four lanes in the guest's grouping:
   ((row0*x + row1*y) + (row2*z + row3)).
   Reads xyz before storing, so point and out may alias. */
static inline void game_transform_point_m4(
    const float matrix[16], const float point[3], float out[4])
{
    const float x = point[0];
    const float y = point[1];
    const float z = point[2];

    for (unsigned lane = 0u; lane < 4u; ++lane) {
        const float along_x = matrix[lane] * x;
        const float along_y = matrix[4u + lane] * y;
        const float along_z = matrix[8u + lane] * z;
        const float offset = matrix[12u + lane];

        out[lane] = (along_x + along_y) + (along_z + offset);
    }
}

static inline void game_matrix_transform_point(
    uint32_t matrix_address, const float point[3], float out[4])
{
    float matrix[16];

    memcpy(matrix, game_guest_memory(matrix_address, sizeof matrix),
        sizeof matrix);
    game_transform_point_m4(matrix, point, out);
}

static inline void game_pose_transform_point(
    const float point[3], float out[4])
{
    game_matrix_transform_point(RECOMP_GAME_MATRIX_CURRENT, point, out);
}

/* 0x284520 / 0x636d0: transforms a direction xyz by the upper 3x4 of a
   row-major matrix into four lanes without translation:
   ((row0*x + row1*y) + row2*z). */
static inline void game_transform_direction_m4(
    const float matrix[12], const float direction[3], float out[4])
{
    const float x = direction[0];
    const float y = direction[1];
    const float z = direction[2];

    for (unsigned lane = 0u; lane < 4u; ++lane) {
        const float along_x = matrix[lane] * x;
        const float along_y = matrix[4u + lane] * y;
        const float along_z = matrix[8u + lane] * z;

        out[lane] = (along_x + along_y) + along_z;
    }
}

/* Hand-decompiled game functions that replace their lifted bodies, bound
   through recomp_lookup_manual. RECOMP_DECOMP chooses the groups that bind:
   unset binds all, "none" none, else a comma list such as "game_math", so
   each group can be checked against the lifted code alone. */
RecompFunction recomp_game_decomp_lookup_manual(uint32_t address);
RecompFunction recomp_game_decomp_lookup_unfiltered(uint32_t address);
bool recomp_game_decomp_enabled(const char *list, const char *group);

RecompFunction recomp_render_xform_lookup_manual(uint32_t address);
RecompFunction recomp_render_mesh_lookup_manual(uint32_t address);
RecompFunction recomp_render_state_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_mesh_lookup_manual(uint32_t address);
RecompFunction recomp_cloth_collide_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_cloth_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_cloth_grid_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_rope_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_accessory_lookup_manual(uint32_t address);
RecompFunction recomp_fighter_pose_lookup_manual(uint32_t address);
RecompFunction recomp_pose_shapes_lookup_manual(uint32_t address);
RecompFunction recomp_stage_height_lookup_manual(uint32_t address);
RecompFunction recomp_game_math_lookup_manual(uint32_t address);
RecompFunction recomp_render_draw_lookup_manual(uint32_t address);
RecompFunction recomp_library_hot_lookup_manual(uint32_t address);

#ifdef __cplusplus
}
#endif

#endif
