/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_decomp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

static uint8_t test_ram[256];
static uint8_t test_matrix_current[64];
static unsigned fallback_memory_calls;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    ++fallback_memory_calls;
    if (address >= RECOMP_GAME_MATRIX_CURRENT &&
        address - RECOMP_GAME_MATRIX_CURRENT + width <= sizeof test_matrix_current) {
        return test_matrix_current + (address - RECOMP_GAME_MATRIX_CURRENT);
    }
    if (address + width <= sizeof test_ram) {
        return test_ram + address;
    }
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

/* The groups bind nothing here; this checks the RECOMP_DECOMP list and shared
   inline helpers in game_decomp.h. */
RecompFunction recomp_render_xform_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_mesh_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_state_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_mesh_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_pose_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_game_math_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_draw_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_library_hot_lookup_manual(uint32_t address) { (void)address; return NULL; }

static uint32_t f32_bits(float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static float bits_to_f32(uint32_t bits)
{
    float value;

    memcpy(&value, &bits, sizeof value);
    return value;
}

static uint64_t f64_bits(double value)
{
    uint64_t bits;

    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static int test_enabled_list(void)
{
    static const struct { const char *list, *group; bool expected; } cases[] = {
        {NULL, "game_math", true},
        {"", "game_math", true},
        {"none", "game_math", false},
        {"game_math", "game_math", true},
        {"render_xform,game_math", "game_math", true},
        {"game_math,render_xform", "render_xform", true},
        {"game_mathx", "game_math", false},
        {"xgame_math", "game_math", false},
        {"render_mesh", "render_mesh_extra", false},
    };
    int failed = 0;

    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        if (recomp_game_decomp_enabled(cases[i].list, cases[i].group) != cases[i].expected) {
            fprintf(stderr, "game_decomp: list '%s' group '%s'\n",
                cases[i].list != NULL ? cases[i].list : "(unset)", cases[i].group);
            failed = 1;
        }
    }
    return failed;
}

static int test_x87_round(void)
{
    const double mid_even_down = 1.0 + 0x1p-24;
    const double mid_even_up = 1.0 + 0x1p-23 + 0x1p-24;
    const double above_mid = 1.0 + 0x1p-24 + 0x1p-52;
    const double extra_bits = 1.0 + 0x1p-40;
    const double neg_zero = -0.0;
    const double tiny_down = 0x1p-200 * mid_even_down;
    const double tiny_up = 0x1p-200 * mid_even_up;
    const double huge_down = 0x1p200 * mid_even_down;
    const double huge_up = 0x1p200 * mid_even_up;

    /* PC=3 (0x037f) and PC=2 (0x027f) preserve full double precision. */
    recomp_runtime.fpu_control_word = 0x037fu;
    if (f64_bits(game_x87_round(extra_bits)) != f64_bits(extra_bits) ||
        f64_bits(game_x87_round(neg_zero)) != f64_bits(neg_zero) ||
        f64_bits(game_x87_round(tiny_down)) != f64_bits(tiny_down) ||
        !isnan(game_x87_round(NAN))) {
        fprintf(stderr, "game_decomp: x87_round PC=3 failed\n");
        return 1;
    }
    recomp_runtime.fpu_control_word = 0x027fu;
    if (f64_bits(game_x87_round(extra_bits)) != f64_bits(extra_bits)) {
        fprintf(stderr, "game_decomp: x87_round PC=2 failed\n");
        return 1;
    }

    /* PC=0 (0x007f): 24-bit tie-to-even, signed zero, Inf/NaN, double range. */
    recomp_runtime.fpu_control_word = 0x007fu;
    if (f64_bits(game_x87_round(mid_even_down)) != f64_bits(1.0) ||
        f64_bits(game_x87_round(mid_even_up)) != f64_bits(1.0 + 0x1p-22) ||
        f64_bits(game_x87_round(above_mid)) != f64_bits(1.0 + 0x1p-23) ||
        f64_bits(game_x87_round(-mid_even_down)) != f64_bits(-1.0) ||
        f64_bits(game_x87_round(-mid_even_up)) != f64_bits(-(1.0 + 0x1p-22)) ||
        f64_bits(game_x87_round(0.0)) != f64_bits(0.0) ||
        f64_bits(game_x87_round(neg_zero)) != f64_bits(neg_zero) ||
        f64_bits(game_x87_round(INFINITY)) != f64_bits((double)INFINITY) ||
        f64_bits(game_x87_round(-INFINITY)) != f64_bits(-(double)INFINITY) ||
        !isnan(game_x87_round(NAN)) ||
        f64_bits(game_x87_round(tiny_down)) != f64_bits(0x1p-200) ||
        f64_bits(game_x87_round(tiny_up)) != f64_bits(0x1p-200 * (1.0 + 0x1p-22)) ||
        f64_bits(game_x87_round(huge_down)) != f64_bits(0x1p200) ||
        f64_bits(game_x87_round(huge_up)) != f64_bits(0x1p200 * (1.0 + 0x1p-22)) ||
        f64_bits(game_x87_round(-huge_up)) != f64_bits(-0x1p200 * (1.0 + 0x1p-22))) {
        fprintf(stderr, "game_decomp: x87_round PC=0 failed\n");
        return 1;
    }
    return 0;
}

static int test_dot3(void)
{
    const float a[3] = {1.0f, 2.0f, 3.0f};
    const float b[3] = {4.0f, 5.0f, 6.0f};
    const float order_pc0_a[3] = {1.0f, 1.0f, 16777216.0f};
    const float ones[3] = {1.0f, 1.0f, 1.0f};
    const float order_pc3_a[3] = {1.0f, 1.0f, 9007199254740992.0f}; /* 2^53 */
    const float prod_vec[3] = {0.0f, 0.0f, 1.0f + 0x1p-12f};

    recomp_runtime.fpu_control_word = 0x037fu;
    if (game_dot3(a, b) != 32.0) {
        fprintf(stderr, "game_decomp: dot3 basic failed\n");
        return 1;
    }
    /* (zz + yy) + xx = (2^53 + 1) + 1 = 2^53, whereas (xx + yy) + zz = 2^53 + 2. */
    if (f64_bits(game_dot3(order_pc3_a, ones)) != f64_bits(9007199254740992.0)) {
        fprintf(stderr, "game_decomp: dot3 PC=3 z,y,x order failed\n");
        return 1;
    }
    /* (1 + 2^-12)^2 = 1 + 2^-11 + 2^-24 stays exact in double. */
    if (f64_bits(game_dot3(prod_vec, prod_vec)) !=
        f64_bits(1.0 + 0x1p-11 + 0x1p-24)) {
        fprintf(stderr, "game_decomp: dot3 PC=3 precision failed\n");
        return 1;
    }

    recomp_runtime.fpu_control_word = 0x007fu;
    /* Under PC=0: (2^24 + 1) rounds to 2^24, then + 1 rounds to 2^24 again. */
    if (f64_bits(game_dot3(order_pc0_a, ones)) != f64_bits(16777216.0)) {
        fprintf(stderr, "game_decomp: dot3 PC=0 z,y,x order failed\n");
        return 1;
    }
    /* Under PC=0: 1 + 2^-11 + 2^-24 rounds tie-to-even to 1 + 2^-11. */
    if (f64_bits(game_dot3(prod_vec, prod_vec)) != f64_bits(1.0 + 0x1p-11)) {
        fprintf(stderr, "game_decomp: dot3 PC=0 rounding failed\n");
        return 1;
    }
    return 0;
}

static int test_vec3_cross(void)
{
    const float x_axis[3] = {1.0f, 0.0f, 0.0f};
    const float y_axis[3] = {0.0f, 1.0f, 0.0f};
    const float u[3] = {1.0f, 2.0f, 3.0f};
    const float v[3] = {4.0f, 5.0f, 6.0f};
    float out[3];
    float aliased[3] = {1.0f, 2.0f, 3.0f};

    game_vec3_cross(x_axis, y_axis, out);
    if (out[0] != 0.0f || out[1] != 0.0f || out[2] != 1.0f) {
        fprintf(stderr, "game_decomp: vec3_cross basis failed\n");
        return 1;
    }

    game_vec3_cross(u, v, out);
    if (out[0] != -3.0f || out[1] != 6.0f || out[2] != -3.0f) {
        fprintf(stderr, "game_decomp: vec3_cross general failed\n");
        return 1;
    }

    /* Aliasing out == a must match lane-by-lane memory writes:
       out[0] = 6*2 - 5*3 = -3;
       out[1] = 4*3 - (-3)*6 = 30;
       out[2] = (-3)*5 - 4*30 = -135. */
    game_vec3_cross(aliased, v, aliased);
    if (aliased[0] != -3.0f || aliased[1] != 30.0f || aliased[2] != -135.0f) {
        fprintf(stderr, "game_decomp: vec3_cross aliasing failed\n");
        return 1;
    }
    return 0;
}

static int test_guest_memory_helpers(void)
{
    uint8_t unaligned[16];
    const float nan_payload = bits_to_f32(0x7fc12345u);

    memset(test_ram, 0, sizeof test_ram);
    memset(unaligned, 0, sizeof unaligned);

    /* Unaligned block load/store preserves exact float bits including -0.0 and NaN. */
    game_guest_float_store(unaligned + 1, 0u, -0.0f);
    game_guest_float_store(unaligned + 1, 1u, 3.25f);
    game_guest_float_store(unaligned + 1, 2u, nan_payload);
    if (f32_bits(game_guest_float_load(unaligned + 1, 0u)) != 0x80000000u ||
        f32_bits(game_guest_float_load(unaligned + 1, 1u)) != f32_bits(3.25f) ||
        f32_bits(game_guest_float_load(unaligned + 1, 2u)) != 0x7fc12345u) {
        fprintf(stderr, "game_decomp: guest_float_load/store failed\n");
        return 1;
    }

    /* Fallback path when recomp_fast_ram is NULL. */
    recomp_fast_ram = NULL;
    fallback_memory_calls = 0u;
    game_guest_write_f32(0x10u, -7.5f);
    if (fallback_memory_calls == 0u ||
        f32_bits(game_guest_read_f32(0x10u)) != f32_bits(-7.5f)) {
        fprintf(stderr, "game_decomp: guest fallback f32 failed\n");
        return 1;
    }
    test_ram[0x20u] = 0x78u;
    test_ram[0x21u] = 0x56u;
    test_ram[0x22u] = 0x34u;
    test_ram[0x23u] = 0x12u;
    if (game_guest_read_u32(0x20u) != 0x12345678u ||
        game_guest_read_u16(0x20u) != 0x5678u ||
        game_guest_read_u16(0x21u) != 0x3456u ||
        game_guest_read_u8(0x23u) != 0x12u) {
        fprintf(stderr, "game_decomp: guest fallback integer reads failed\n");
        return 1;
    }

    /* Fast-path RAM lookup (low address and cached alias) bypasses fallback. */
    recomp_fast_ram = test_ram;
    fallback_memory_calls = 0u;
    game_guest_write_f32(0x80000010u, 12.25f);
    if (fallback_memory_calls != 0u ||
        f32_bits(game_guest_read_f32(0x10u)) != f32_bits(12.25f) ||
        game_guest_read_u32(0x80000020u) != 0x12345678u ||
        game_guest_read_u16(0x80000020u) != 0x5678u ||
        game_guest_read_u8(0x80000023u) != 0x12u) {
        fprintf(stderr, "game_decomp: guest fast-path failed\n");
        return 1;
    }
    recomp_fast_ram = NULL;
    return 0;
}

static int test_matrix_transforms(void)
{
    /* Row 0..3 chosen so lane 0 tests exact grouping ((row0*x + row1*y) + (row2*z + row3)):
       (16777216 + 0) + (1 + 1) = 16777218, whereas (((16777216 + 0) + 1) + 1) = 16777216. */
    const float matrix[16] = {
        16777216.0f,  2.0f,  0.0f, 0.5f,
        0.0f,         3.0f,  0.0f, 0.25f,
        1.0f,         0.0f,  4.0f, 0.125f,
        1.0f,        10.0f, 20.0f, 1.0f,
    };
    float point[4] = {1.0f, 2.0f, 1.0f, 99.0f};
    float out[4];

    recomp_fast_ram = NULL;
    memcpy(test_matrix_current, matrix, sizeof matrix);
    game_pose_transform_point(point, out);
    if (out[0] != 16777218.0f || out[1] != 18.0f ||
        out[2] != 24.0f || out[3] != 2.125f) {
        fprintf(stderr, "game_decomp: pose_transform_point failed\n");
        return 1;
    }

    /* In-place point == out must produce identical results. */
    game_transform_point_m4(matrix, point, point);
    if (point[0] != out[0] || point[1] != out[1] ||
        point[2] != out[2] || point[3] != out[3]) {
        fprintf(stderr, "game_decomp: transform_point_m4 in-place failed\n");
        return 1;
    }

    /* Direction transform ignores row 3. */
    {
        const float dir[3] = {1.0f, 2.0f, 1.0f};

        game_transform_direction_m4(matrix, dir, out);
        if (out[0] != 16777216.0f || out[1] != 8.0f ||
            out[2] != 4.0f || out[3] != 1.125f) {
            fprintf(stderr, "game_decomp: transform_direction_m4 failed\n");
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    if (test_enabled_list() != 0) return 1;
    if (test_x87_round() != 0) return 1;
    if (test_dot3() != 0) return 1;
    if (test_vec3_cross() != 0) return 1;
    if (test_guest_memory_helpers() != 0) return 1;
    if (test_matrix_transforms() != 0) return 1;
    return 0;
}
