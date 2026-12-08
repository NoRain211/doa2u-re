/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled skeleton, trig, matrix-rotation and stage-pick math:
   0x63630, 0x636d0, 0x63780, 0x144940, 0x145750, 0x283110, 0x283230,
   0x283370, 0x2835b0, 0x2835c0, 0x2835e0, 0x283610, 0x2836c0, 0x2852c0,
   0x285330, 0x2853e0, 0x285450, 0x285500 and 0x285570. Each
   replacement keeps the lifted function's guest RAM writes, leftover stack
   frames, register results and float rounding, so rollback peers and SyncTest
   see the same state. */
#include "game_decomp_abi.h"

enum {
    /* g_matrix_current: the four float4 rows composed by the matrix multiply at
       0x2bffba. Rows 0-2 are the basis, row 3 the translation that positions
       pick up and directions do not. */
    GUEST_WORLD_MATRIX = 0x00ea6080,
    /* g_node_world_position / g_node_world_direction: the two float4 results of
       0x636d0, one 32-byte scratch block; the node list copies their xyz out. */
    GUEST_NODE_POSITION = 0x00854e30,
    GUEST_NODE_DIRECTION = 0x00854e40,
    /* Four 4x4 basis matrices filled by 0x63510 (stride 0x40). */
    GUEST_BASIS_MATRICES = 0x00854e50,
    /* 16 float4 orthonormalization probe directions (stride 0x10). */
    GUEST_ORTHO_DIRECTIONS = 0x00654970,
    /* Stage collision vertex-table descriptors read by 0x144940. */
    GUEST_STAGE_TABLE_0 = 0x00e0d65c,
    GUEST_STAGE_TABLE_1 = 0x00e0d6fc,
    /* 65536-entry float sine table read by 0x2835b0 / 0x2835c0. */
    GUEST_SIN_TABLE = 0x00e65f68
};

/* 0x00283370: fast SSE continued-fraction atanf using Intel RCPSS estimates. */
static float atan_fast_eval(float x)
{
    const float c_de0 = game_bits_to_f32(0xbdbbb0f6u);
    const float c_de4 = game_bits_to_f32(0xbfb2a61fu);
    const float c_de8 = game_bits_to_f32(0xc2bcc9b1u);
    const float c_dec = game_bits_to_f32(0x414e36d1u);
    const float c_df0 = game_bits_to_f32(0x3fa3cf0fu);
    const float c_df4 = game_bits_to_f32(0x400c9f34u);
    const float c_df8 = game_bits_to_f32(0x40da37c2u);
    const float c_dfc = game_bits_to_f32(0x41e1a443u);
    const float neg_abs = game_bits_to_f32(game_f32_to_bits(x) | 0x80000000u);

    /* 0x28338b: COMISS -|x|, -1.0f; JC large_branch (jumps on < -1 or NaN). */
    if (neg_abs >= -1.0f) {
        const float x2 = x * x;
        float t = recomp_rcpss(c_df0 + x2) * c_de0;

        t = recomp_rcpss(t + (c_df4 + x2)) * c_de4;
        t = recomp_rcpss(t + (c_df8 + x2)) * c_de8;
        t = recomp_rcpss(t + (c_dfc + x2));
        return (x * c_dec) * t;
    } else {
        const float inv = recomp_rcpss(x);
        const float inv2 = inv * inv;
        float t = recomp_rcpss(c_df0 + inv2) * c_de0;
        const float half_pi = game_bits_to_f32(
            (game_f32_to_bits(x) & 0x80000000u) | 0x3fc90fdbu);

        t = recomp_rcpss(t + (c_df4 + inv2)) * c_de4;
        t = recomp_rcpss(t + (c_df8 + inv2)) * c_de8;
        t = recomp_rcpss(t + (c_dfc + inv2)) * (inv * c_dec);
        return half_pi - t;
    }
}

static void atan_fast(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const float x = game_guest_read_f32(entry_esp + 4u);
    float res;
    uint32_t res_bits;

    *recomp_memory_u32(entry_esp - 4u) = recomp_runtime.registers.ebp;
    res = atan_fast_eval(x);
    res_bits = game_f32_to_bits(res);
    *recomp_memory_u32(entry_esp + 4u) = res_bits;
    recomp_runtime.xmm[0].u[0] = res_bits;
    game_x87_push((double)res);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x002835b0: table sine for 16-bit angle (65536 = 2*pi), returned on ST(0). */
static void sin_u16(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t idx = (uint32_t)*recomp_memory_u16(entry_esp + 4u);

    game_x87_push((double)game_guest_read_f32(GUEST_SIN_TABLE + idx * 4u));
    kernel_return_caller_cleanup(idx);
}

/* 0x002835c0: table cosine for 16-bit angle, returned on ST(0). */
static void cos_u16(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t raw = *recomp_memory_u32(entry_esp + 4u) + 0x4000u;
    const uint32_t idx = raw & 0xffffu;

    game_x87_push((double)game_guest_read_f32(GUEST_SIN_TABLE + idx * 4u));
    recomp_runtime.registers.ecx = idx;
    kernel_return_caller_cleanup(raw);
}

/* 0x00283610: cdecl (angle, float out[2]), writes (sin, cos) from 0xe65f68. */
static void sincos_u16(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t angle = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t out_addr = *recomp_memory_u32(entry_esp + 8u);
    const uint32_t c_idx = (angle + 0x4000u) & 0xffffu;
    const uint32_t s_bits = game_guest_read_u32(GUEST_SIN_TABLE + (angle & 0xffffu) * 4u);
    const uint32_t c_bits = game_guest_read_u32(GUEST_SIN_TABLE + c_idx * 4u);

    *recomp_memory_u32(out_addr) = s_bits;
    *recomp_memory_u32(out_addr + 4u) = c_bits;
    recomp_runtime.registers.ecx = out_addr;
    recomp_runtime.registers.edx = c_bits;
    kernel_return_caller_cleanup(c_idx);
}

/* 0x002835e0: cdecl (angle, float *sin_out, float *cos_out), table sine and
   cosine of a 16-bit angle written through two pointers. */
static void sincos_u16_split(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t angle = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t s_bits =
        *recomp_memory_u32(GUEST_SIN_TABLE + (angle & 0xffffu) * 4u);
    const uint32_t c_idx = (angle + 0x4000u) & 0xffffu;
    uint32_t c_out;
    uint32_t c_bits;

    *recomp_memory_u32(*recomp_memory_u32(entry_esp + 8u)) = s_bits;
    c_out = *recomp_memory_u32(entry_esp + 12u);
    c_bits = *recomp_memory_u32(GUEST_SIN_TABLE + c_idx * 4u);
    *recomp_memory_u32(c_out) = c_bits;
    recomp_runtime.registers.ecx = c_out;
    recomp_runtime.registers.edx = c_idx;
    kernel_return_caller_cleanup(c_bits);
}

/* Shared body of 0x00283110 (sincos_f32), cdecl (angle, float *sin_out,
   float *cos_out), with ESP = `entry_esp` at its first instruction. The angle
   in radians is scaled by 2/pi into quarter turns: the integer part, from
   CVTTSS2SI (0x80000000 for NaN or out of range), picks the quadrant sign and
   whether the fraction folds to 1 - f, and cosine is the same with one quarter
   turn added. Each fraction then goes through an odd polynomial in sin(pi/2
   * t), its sign ORed into t. The sign words are stored first and read back
   from the outputs, so aliased outputs behave as the original's. EAX and EDX
   come back as the sine and cosine sign words, ECX as cos_out; EBX, ESI and
   EDI are pushed and restored. */
static void sincos_f32_at(uint32_t entry_esp)
{
    const float c_two_over_pi = game_bits_to_f32(0x3f22f983u);
    const float c3 = game_bits_to_f32(0xbb996966u);
    const float c2 = game_bits_to_f32(0x3da335e3u);
    const float c1 = game_bits_to_f32(0xbf255de7u);
    const float c0 = game_bits_to_f32(0x3fc90fdbu);
    const uint32_t angle_bits = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t s_out = *recomp_memory_u32(entry_esp + 8u);
    const uint32_t c_out = *recomp_memory_u32(entry_esp + 12u);
    const float turns = game_bits_to_f32(angle_bits & 0x7fffffffu) * c_two_over_pi;
    const float turns_c = turns + 1.0f;
    const int32_t quarter_c = MMX_CVT_F2I(turns_c, 1);
    const int32_t quarter_s = MMX_CVT_F2I(turns, 1);
    const uint32_t sign_c = ((uint32_t)quarter_c << 30) & 0x80000000u;
    const uint32_t sign_s =
        (angle_bits & 0x80000000u) ^ (((uint32_t)quarter_s << 30) & 0x80000000u);
    float t_c = turns_c - (float)quarter_c;
    float t_s = turns - (float)quarter_s;
    float t2_c;
    float t2_s;
    float p_c;
    float p_s;

    *recomp_memory_u32(entry_esp - 4u) = recomp_runtime.registers.ebp;
    *recomp_memory_u32(entry_esp - 8u) = recomp_runtime.registers.ebx;
    *recomp_memory_u32(entry_esp - 12u) = recomp_runtime.registers.esi;
    *recomp_memory_u32(entry_esp - 16u) = recomp_runtime.registers.edi;

    if ((quarter_c & 1) != 0) t_c = 1.0f - t_c;
    if ((quarter_s & 1) != 0) t_s = 1.0f - t_s;
    *recomp_memory_u32(c_out) = sign_c;
    *recomp_memory_u32(s_out) = sign_s;

    t2_c = t_c * t_c;
    t2_s = t_s * t_s;
    p_c = ((t2_c * c3 + c2) * t2_c + c1) * t2_c + c0;
    p_s = ((t2_s * c3 + c2) * t2_s + c1) * t2_s + c0;
    p_c = p_c * game_bits_to_f32(game_f32_to_bits(t_c) | *recomp_memory_u32(c_out));
    p_s = p_s * game_bits_to_f32(game_f32_to_bits(t_s) | *recomp_memory_u32(s_out));
    *recomp_memory_u32(c_out) = game_f32_to_bits(p_c);
    *recomp_memory_u32(s_out) = game_f32_to_bits(p_s);

    recomp_runtime.registers.eax = sign_s;
    recomp_runtime.registers.ecx = c_out;
    recomp_runtime.registers.edx = sign_c;
}

static void sincos_f32(void)
{
    sincos_f32_at(recomp_runtime.registers.esp);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x00283230's body with ESP = `entry_esp`: cdecl (angle, float out[2]),
   pushes (angle, out, out + 1) and calls 0x283110, so out[0] gets the sine
   and out[1] the cosine. */
static void sincos_f32_pair_at(uint32_t entry_esp)
{
    const uint32_t out = *recomp_memory_u32(entry_esp + 8u);

    *recomp_memory_u32(entry_esp - 4u) = out + 4u;
    *recomp_memory_u32(entry_esp - 8u) = out;
    *recomp_memory_u32(entry_esp - 12u) = *recomp_memory_u32(entry_esp + 4u);
    *recomp_memory_u32(entry_esp - 16u) = 0x00283243u;
    sincos_f32_at(entry_esp - 16u);
}

static void sincos_f32_pair(void)
{
    sincos_f32_pair_at(recomp_runtime.registers.esp);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* Shared body of 0x002836c0 (atan2_u16): returns 16-bit scaled angle in EAX
   and mirrors the exact stack spills below entry_esp. */
static uint32_t atan2_u16_body(float y, float x, uint32_t entry_esp, uint32_t saved_ebp)
{
    const uint32_t x_bits = game_f32_to_bits(x);
    const uint32_t y_bits = game_f32_to_bits(y);
    const float atan_res = atan_fast_eval(y / x);
    const uint32_t atan_bits = game_f32_to_bits(atan_res);
    float angle = atan_res;
    float scaled;
    int32_t result;

    if ((x_bits & 0x80000000u) != 0u) {
        angle = angle + game_bits_to_f32((y_bits & 0x80000000u) | 0x40490fdbu);
    }
    scaled = angle * game_bits_to_f32(0x4622f983u);
    result = game_cvttss2si(scaled);

    *recomp_memory_u32(entry_esp + 8u) = game_f32_to_bits(angle);
    *recomp_memory_u32(entry_esp - 4u) = saved_ebp;
    *recomp_memory_u32(entry_esp - 8u) = atan_bits;
    *recomp_memory_u32(entry_esp - 12u) = 0x002836e6u;
    *recomp_memory_u32(entry_esp - 16u) = entry_esp - 4u;
    recomp_runtime.fpu_stack[(recomp_runtime.fpu_top - 1u) & 7u] = (double)atan_res;
    recomp_runtime.xmm[0].u[0] = game_f32_to_bits(scaled);
    return (uint32_t)result;
}

static void atan2_u16(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t angle = atan2_u16_body(game_guest_read_f32(entry_esp + 4u),
        game_guest_read_f32(entry_esp + 8u), entry_esp, recomp_runtime.registers.ebp);
    kernel_return_caller_cleanup(angle);
}

/* Rotates rows a and b of g_matrix_current by (s, c), all four lanes:
   a' = c*a + s*b, b' = c*b - s*a. */
static void rotate_world_rows(unsigned row_a, unsigned row_b, float s, float c)
{
    float a[4];
    float b[4];
    float out_a[4];
    float out_b[4];

    game_guest_read_vec4(GUEST_WORLD_MATRIX + row_a * 16u, a);
    game_guest_read_vec4(GUEST_WORLD_MATRIX + row_b * 16u, b);
    for (unsigned lane = 0u; lane < 4u; ++lane) {
        out_a[lane] = (c * a[lane]) + (s * b[lane]);
        out_b[lane] = (c * b[lane]) - (s * a[lane]);
    }
    game_guest_write_vec4(GUEST_WORLD_MATRIX + row_a * 16u, out_a);
    game_guest_write_vec4(GUEST_WORLD_MATRIX + row_b * 16u, out_b);
}

/* 0x002852c0 / 0x002853e0 / 0x00285500: rotate two rows of g_matrix_current
   by a 16-bit angle using sincos_u16 (0x283610). */
static void matrix_stack_rotate_rows(unsigned row_a, unsigned row_b, uint32_t call_ret)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t angle = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t s_idx = angle & 0xffffu;
    const uint32_t c_idx = (angle + 0x4000u) & 0xffffu;
    const uint32_t s_bits = game_guest_read_u32(GUEST_SIN_TABLE + s_idx * 4u);
    const uint32_t c_bits = game_guest_read_u32(GUEST_SIN_TABLE + c_idx * 4u);

    rotate_world_rows(row_a, row_b, game_bits_to_f32(s_bits), game_bits_to_f32(c_bits));

    /* Mirror leftover stack frame from SUB ESP,0x10; CALL 0x283610; PUSH ECX. */
    *recomp_memory_u32(entry_esp - 4u) = c_bits;
    *recomp_memory_u32(entry_esp - 8u) = s_bits;
    *recomp_memory_u32(entry_esp - 12u) = s_bits;
    *recomp_memory_u32(entry_esp - 16u) = c_bits;
    *recomp_memory_u32(entry_esp - 20u) = entry_esp - 8u;
    *recomp_memory_u32(entry_esp - 24u) = angle;
    *recomp_memory_u32(entry_esp - 28u) = call_ret;

    recomp_runtime.registers.ecx = entry_esp - 8u;
    recomp_runtime.registers.edx = c_bits;
    kernel_return_caller_cleanup(c_idx);
}

/* 0x00285330 / 0x00285450 / 0x00285570: the same rotations by a float angle
   in radians, through sincos_f32_pair (0x283230) into out[2] at ESP - 8. The
   sine and cosine are then copied down to ESP - 0x0c / ESP - 0x10 and ECX is
   pushed over the pair's out argument, so every word of that call chain stays
   below ESP. EAX and EDX keep 0x283110's sign words. */
static void matrix_stack_rotate_rows_rad(unsigned row_a, unsigned row_b, uint32_t call_ret)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    uint32_t s_bits;
    uint32_t c_bits;

    *recomp_memory_u32(entry_esp - 0x14u) = entry_esp - 8u;
    *recomp_memory_u32(entry_esp - 0x18u) = *recomp_memory_u32(entry_esp + 4u);
    *recomp_memory_u32(entry_esp - 0x1cu) = call_ret;
    sincos_f32_pair_at(entry_esp - 0x1cu);

    c_bits = *recomp_memory_u32(entry_esp - 4u);
    *recomp_memory_u32(entry_esp - 0x10u) = c_bits;
    s_bits = *recomp_memory_u32(entry_esp - 8u);
    *recomp_memory_u32(entry_esp - 0x0cu) = s_bits;
    *recomp_memory_u32(entry_esp - 0x14u) = recomp_runtime.registers.ecx;
    rotate_world_rows(row_a, row_b, game_bits_to_f32(s_bits), game_bits_to_f32(c_bits));
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void matrix_stack_rotate_x_rad(void)
{
    matrix_stack_rotate_rows_rad(1u, 2u, 0x00285342u);
}

static void matrix_stack_rotate_y_rad(void)
{
    matrix_stack_rotate_rows_rad(2u, 0u, 0x00285462u);
}

static void matrix_stack_rotate_z_rad(void)
{
    matrix_stack_rotate_rows_rad(0u, 1u, 0x00285582u);
}

static void matrix_stack_rotate_x(void)
{
    matrix_stack_rotate_rows(1u, 2u, 0x002852d2u);
}

static void matrix_stack_rotate_y(void)
{
    matrix_stack_rotate_rows(2u, 0u, 0x002853f2u);
}

static void matrix_stack_rotate_z(void)
{
    matrix_stack_rotate_rows(0u, 1u, 0x00285512u);
}

/* 0x00283840: normalize a guest vec3 in place, reproducing the exact stack
   frame words left by 0x283840 and 0x282f50 below call_esp. */
static void vec3_normalize_at(
    uint32_t vec_addr,
    uint32_t call_ret,
    uint32_t call_esp,
    uint32_t cur_ebp,
    uint32_t cur_esi)
{
    const uint32_t s = call_esp - 4u;
    float v[3];
    float len2;
    uint32_t len2_bits;

    *recomp_memory_u32(s) = call_ret;
    memcpy(v, game_guest_memory(vec_addr, sizeof v), sizeof v);
    /* Exact 0x283844..0x283868 order: (x*x + y*y) + z*z. */
    len2 = (v[0] * v[0] + v[1] * v[1]) + v[2] * v[2];
    len2_bits = game_f32_to_bits(len2);

    *recomp_memory_u32(s - 4u) = len2_bits;
    *recomp_memory_u32(s - 8u) = cur_esi;
    recomp_runtime.registers.ecx = len2_bits;

    if (len2 > 0.0f) {
        const float rsqrt = game_rsqrt_refined(len2);
        const double r = (double)rsqrt;
        double scaled_y;
        double scaled_z;
        const uint32_t top = recomp_runtime.fpu_top;

        *recomp_memory_u32(s - 12u) = len2_bits;
        *recomp_memory_u32(s - 16u) = 0x00283885u;
        *recomp_memory_u32(s - 20u) = cur_ebp;
        *recomp_memory_u32(s - 24u) = game_f32_to_bits(rsqrt);

        v[0] = (float)game_x87_round(r * (double)v[0]);
        scaled_y = game_x87_round(r * (double)v[1]);
        v[1] = (float)scaled_y;
        scaled_z = game_x87_round(r * (double)v[2]);
        v[2] = (float)scaled_z;
        memcpy(game_guest_memory(vec_addr, sizeof v), v, sizeof v);

        recomp_runtime.fpu_stack[(top - 1u) & 7u] = scaled_z;
        recomp_runtime.fpu_stack[(top - 2u) & 7u] = scaled_y;
        recomp_runtime.registers.eax = len2_bits;
    }
}

/* 0x00283c60: subtract the projection of src onto axis from src and store 16
   bytes into dst. The original writes only 12 bytes to its 16-byte-aligned
   scratch slot before reloading 16 bytes with MOVUPS, so lane 3 picks up
   whatever word sits at scratch+0xc on the guest stack; reproducing the exact
   stack address keeps lane 3 bit-identical to the lifted call chain. */
static void vec4_remove_axis_at(
    uint32_t dst_addr,
    uint32_t src_addr,
    uint32_t axis_addr,
    uint32_t call_ret,
    uint32_t call_esp,
    uint32_t cur_ebp)
{
    const uint32_t scratch = ((call_esp - 8u) & 0xfffffff0u) - 0x10u;
    float src[4];
    float axis[3];
    float dot;
    float len2;

    *recomp_memory_u32(call_esp - 4u) = call_ret;
    *recomp_memory_u32(call_esp - 8u) = cur_ebp;
    memcpy(src, game_guest_memory(src_addr, sizeof src), sizeof src);
    memcpy(axis, game_guest_memory(axis_addr, sizeof axis), sizeof axis);

    dot = (src[2] * axis[2] + src[1] * axis[1]) + src[0] * axis[0];
    len2 = (axis[0] * axis[0] + axis[1] * axis[1]) + axis[2] * axis[2];
    if (dot == 0.0f || len2 == 0.0f) {
        if (src_addr != dst_addr) {
            memcpy(game_guest_memory(dst_addr, sizeof src), src, sizeof src);
        }
        recomp_runtime.registers.eax = dst_addr;
        recomp_runtime.registers.ecx = axis_addr;
        recomp_runtime.registers.edx = src_addr;
        return;
    }

    {
        const float scale = dot / len2;
        float proj[4];
        float out[4];
        unsigned lane;

        proj[0] = axis[0] * scale;
        proj[1] = axis[1] * scale;
        proj[2] = axis[2] * scale;
        memcpy(game_guest_memory(scratch, 3u * sizeof(float)), proj, 3u * sizeof(float));
        memcpy(&proj[3], game_guest_memory(scratch + 12u, sizeof(float)), sizeof(float));

        for (lane = 0u; lane < 4u; ++lane) {
            out[lane] = src[lane] - proj[lane];
        }
        memcpy(game_guest_memory(dst_addr, sizeof out), out, sizeof out);
        recomp_runtime.registers.eax = scratch;
        recomp_runtime.registers.ecx = dst_addr;
        recomp_runtime.registers.edx = src_addr;
    }
}

/* Shared float4 projection: the world position picks up the translation row
   (0x284260 and 0x636d0's position), the world direction does not. The guest
   computes ((row0*x + row1*y) + (row2*z + row3)), so the grouping is kept. */
static void matrix_project_point(
    float rows[4][4], float x, float y, float z, float out[4])
{
    unsigned lane;

    for (lane = 0; lane < 4u; ++lane) {
        out[lane] = (rows[0][lane] * x + rows[1][lane] * y) +
            (rows[2][lane] * z + rows[3][lane]);
    }
}

static void matrix_project_direction(
    float rows[4][4], float x, float y, float z, float out[4])
{
    unsigned lane;

    for (lane = 0; lane < 4u; ++lane) {
        out[lane] = (rows[0][lane] * x + rows[1][lane] * y) +
            rows[2][lane] * z;
    }
}

/* One entry of the node palette 0x63510 returns: the position the draw part
   wants at +0x00 and its direction at +0x10. The two spare dwords (+0x0c and
   +0x1c) are never read by 0x636d0. */
typedef struct NodeRecord {
    float position[3];
    float unused_position;
    float direction[3];
} NodeRecord;

/* Publishes both float4 results in the 0x854e30 scratch block. */
static void store_node_result(
    const float position[4], const float direction[4])
{
    game_guest_write_vec4(GUEST_NODE_POSITION, position);
    game_guest_write_vec4(GUEST_NODE_DIRECTION, direction);
}

/* 0x000636d0: transform the node record at eax by the current matrix, leaving
   the world position at 0x854e30 and the world direction at 0x854e40. */
static void node_transform_apply(void)
{
    float rows[4][4];
    float position[4];
    float direction[4];
    NodeRecord node;
    unsigned lane;

    memcpy(rows, game_guest_memory(GUEST_WORLD_MATRIX, sizeof rows), sizeof rows);
    memcpy(&node, game_guest_memory(recomp_runtime.registers.eax, sizeof node),
        sizeof node);

    matrix_project_point(rows,
        node.position[0], node.position[1], node.position[2], position);
    matrix_project_direction(rows,
        node.direction[0], node.direction[1], node.direction[2], direction);
    store_node_result(position, direction);

    /* The lifted body ends with the packed intermediates still in xmm0..xmm6:
       the direction, the broadcast x, the scaled rows 1 and 2, row 3, the
       translated row 2 and the position. A later routine that shuffles one of
       them forward reads the same bits as the original this way. */
    for (lane = 0; lane < 4u; ++lane) {
        recomp_runtime.xmm[0].f[lane] = direction[lane];
        recomp_runtime.xmm[1].f[lane] = node.direction[0];
        recomp_runtime.xmm[2].f[lane] =
            rows[1][lane] * node.direction[1];
        recomp_runtime.xmm[3].f[lane] =
            rows[2][lane] * node.direction[2];
        recomp_runtime.xmm[4].f[lane] = rows[3][lane];
        recomp_runtime.xmm[5].f[lane] =
            rows[2][lane] * node.position[2] + rows[3][lane];
        recomp_runtime.xmm[6].f[lane] = position[lane];
    }

    /* The lifted body ends with eax holding the direction address; no caller
       reads it, but keep the register as the original left it. */
    recomp_runtime.registers.eax = GUEST_NODE_DIRECTION;
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* Shared body of 0x00063630 (world_matrix_orthonormalize): builds the four
   rows of g_matrix_current from the basis table at 0x854e50 and direction
   entry 0x654970 + (index << 4), then Gram-Schmidt orthonormalizes rows 2, 1
   and 0 via 0x283840 and 0x283c60. Reproduces the original stack frame depth
   and spills so 0x283c60's fourth-lane stack reads match the lifted chain. */
static void world_matrix_orthonormalize_body(
    uint32_t index,
    uint32_t call_ret,
    uint32_t call_esp,
    uint32_t saved_ebx,
    uint32_t saved_ebp,
    uint32_t saved_esi,
    uint32_t saved_edi)
{
    const uint32_t entry_esp = call_esp - 4u;
    const uint32_t sp = entry_esp - 16u;
    const uint32_t dir_addr = GUEST_ORTHO_DIRECTIONS + (index << 4);
    float dir[3];
    unsigned row;

    *recomp_memory_u32(entry_esp) = call_ret;
    *recomp_memory_u32(entry_esp - 4u) = saved_ebx;
    *recomp_memory_u32(entry_esp - 8u) = saved_ebp;
    *recomp_memory_u32(entry_esp - 12u) = saved_esi;
    *recomp_memory_u32(entry_esp - 16u) = saved_edi;

    memcpy(dir, game_guest_memory(dir_addr, sizeof dir), sizeof dir);
    for (row = 0u; row < 4u; ++row) {
        float basis[3][4];
        float out[4];
        unsigned lane;

        memcpy(basis, game_guest_memory(GUEST_BASIS_MATRICES + row * 0x40u, sizeof basis),
            sizeof basis);
        for (lane = 0u; lane < 4u; ++lane) {
            float value = basis[0][lane] * dir[0];

            value = value + basis[1][lane] * dir[1];
            out[lane] = value + basis[2][lane] * dir[2];
        }
        memcpy(game_guest_memory(GUEST_WORLD_MATRIX + row * 0x10u, sizeof out), out, sizeof out);
    }

    /* Final 0x284520 call's argument and return slot, visible if row 2 has
       zero length and 0x283840 skips calling 0x282f50. */
    *recomp_memory_u32(sp - 4u) = GUEST_WORLD_MATRIX + 0x30u;
    *recomp_memory_u32(sp - 8u) = 0x0006365au;
    recomp_runtime.registers.eax = GUEST_WORLD_MATRIX + 0x30u;

    vec3_normalize_at(GUEST_WORLD_MATRIX + 0x20u, 0x0006366du, sp, 0u,
        GUEST_BASIS_MATRICES + 0x100u);

    *recomp_memory_u32(sp - 4u) = GUEST_WORLD_MATRIX + 0x20u;
    *recomp_memory_u32(sp - 8u) = GUEST_WORLD_MATRIX + 0x10u;
    *recomp_memory_u32(sp - 12u) = GUEST_WORLD_MATRIX + 0x10u;
    vec4_remove_axis_at(GUEST_WORLD_MATRIX + 0x10u, GUEST_WORLD_MATRIX + 0x10u,
        GUEST_WORLD_MATRIX + 0x20u, 0x00063681u, sp - 12u, 0u);

    vec3_normalize_at(GUEST_WORLD_MATRIX + 0x10u, 0x0006368eu, sp, 0u,
        GUEST_BASIS_MATRICES + 0x100u);

    *recomp_memory_u32(sp - 4u) = GUEST_WORLD_MATRIX + 0x20u;
    *recomp_memory_u32(sp - 8u) = GUEST_WORLD_MATRIX;
    *recomp_memory_u32(sp - 12u) = GUEST_WORLD_MATRIX;
    vec4_remove_axis_at(GUEST_WORLD_MATRIX, GUEST_WORLD_MATRIX,
        GUEST_WORLD_MATRIX + 0x20u, 0x000636a2u, sp - 12u, 0u);

    /* Original does not clean ESP between the two 0x283c60 calls on row 0. */
    *recomp_memory_u32(sp - 16u) = GUEST_WORLD_MATRIX + 0x10u;
    *recomp_memory_u32(sp - 20u) = GUEST_WORLD_MATRIX;
    *recomp_memory_u32(sp - 24u) = GUEST_WORLD_MATRIX;
    vec4_remove_axis_at(GUEST_WORLD_MATRIX, GUEST_WORLD_MATRIX,
        GUEST_WORLD_MATRIX + 0x10u, 0x000636b6u, sp - 24u, 0u);

    /* Tail jump to 0x283840 on row 0 after restoring callee-saved registers. */
    vec3_normalize_at(GUEST_WORLD_MATRIX, call_ret, call_esp, saved_ebp, saved_esi);
}

/* 0x00063630: custom convention, index arrives in EAX; tail-jumps to 0x283840. */
static void world_matrix_orthonormalize(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t call_ret = *recomp_memory_u32(entry_esp);

    world_matrix_orthonormalize_body(
        recomp_runtime.registers.eax,
        call_ret,
        entry_esp + 4u,
        recomp_runtime.registers.ebx,
        recomp_runtime.registers.ebp,
        recomp_runtime.registers.esi,
        recomp_runtime.registers.edi);
    recomp_runtime.registers.esp = entry_esp + 4u;
}

/* 0x00063780: custom convention, descriptor pointer arrives in EAX. Builds the
   four basis matrices through 0x63510, then walks the command stream at
   *(desc+4): tags < 0x10 orthonormalize g_matrix_current via 0x63630, each
   node transforms through 0x636d0, and its world position/direction xyz are
   copied to every listed destination until -1. */
static void node_list_transform(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t desc = recomp_runtime.registers.eax;
    const uint32_t saved_ebx = recomp_runtime.registers.ebx;
    const uint32_t saved_ebp = recomp_runtime.registers.ebp;
    const uint32_t saved_esi = recomp_runtime.registers.esi;
    const uint32_t saved_edi = recomp_runtime.registers.edi;
    uint32_t cursor = *recomp_memory_u32(desc + 4u);
    const uint32_t basis_arg = *recomp_memory_u32(desc + 8u);
    uint32_t node_ptr;
    uint32_t tag;

    *recomp_memory_u32(entry_esp - 4u) = saved_ebx;
    *recomp_memory_u32(entry_esp - 8u) = saved_edi;

    recomp_runtime.registers.esp = entry_esp - 8u;
    kernel_call_guest_at(0x0006378eu, 0x00063510u, &basis_arg, 1u);
    recomp_runtime.registers.esp = entry_esp;
    node_ptr = recomp_runtime.registers.eax;

    tag = *recomp_memory_u32(cursor);
    cursor += 4u;
    if (tag != 0u) {
        uint32_t cur_esi = saved_esi;
        float last_rows[4][4];
        float last_position[4];
        float last_direction[4];
        NodeRecord last_node;

        *recomp_memory_u32(entry_esp - 12u) = saved_esi;
        do {
            float rows[4][4];
            uint32_t out_ptr;

            if (tag < 0x10u) {
                world_matrix_orthonormalize_body(tag, 0x000637abu, entry_esp - 12u,
                    node_ptr, saved_ebp, cur_esi, cursor);
            }
            memcpy(rows, game_guest_memory(GUEST_WORLD_MATRIX, sizeof rows), sizeof rows);

            out_ptr = *recomp_memory_u32(cursor);
            cursor += 4u;
            for (;;) {
                NodeRecord node;
                float position[4];
                float direction[4];

                memcpy(&node, game_guest_memory(node_ptr, sizeof node), sizeof node);
                matrix_project_point(rows,
                    node.position[0], node.position[1], node.position[2], position);
                matrix_project_direction(rows,
                    node.direction[0], node.direction[1], node.direction[2], direction);
                store_node_result(position, direction);
                *recomp_memory_u32(entry_esp - 16u) = 0x000637b7u;
                node_ptr += 0x20u;

                memcpy(last_rows, rows, sizeof rows);
                memcpy(last_position, position, sizeof position);
                memcpy(last_direction, direction, sizeof direction);
                last_node = node;

                do {
                    uint8_t *dst = game_guest_memory(out_ptr, 6u * sizeof(float));

                    memcpy(dst, position, 3u * sizeof(float));
                    memcpy(dst + 3u * sizeof(float), direction, 3u * sizeof(float));
                    out_ptr = *recomp_memory_u32(cursor);
                    cursor += 4u;
                } while (out_ptr != 0xffffffffu);

                out_ptr = *recomp_memory_u32(cursor);
                cursor += 4u;
                if (out_ptr == 0xffffffffu) break;
            }

            cur_esi = 0xffffffffu;
            tag = *recomp_memory_u32(cursor);
            cursor += 4u;
        } while (tag != 0u);

        /* Mirror XMM registers left by the final 0x636d0 and MOVSS XMM0,[0x854e48]. */
        recomp_runtime.xmm[0].f[0] = last_direction[2];
        recomp_runtime.xmm[0].u[1] = 0u;
        recomp_runtime.xmm[0].u[2] = 0u;
        recomp_runtime.xmm[0].u[3] = 0u;
        for (unsigned lane = 0u; lane < 4u; ++lane) {
            recomp_runtime.xmm[1].f[lane] = last_node.direction[0];
            recomp_runtime.xmm[2].f[lane] =
                last_rows[1][lane] * last_node.direction[1];
            recomp_runtime.xmm[3].f[lane] =
                last_rows[2][lane] * last_node.direction[2];
            recomp_runtime.xmm[4].f[lane] = last_rows[3][lane];
            recomp_runtime.xmm[5].f[lane] =
                last_rows[2][lane] * last_node.position[2] + last_rows[3][lane];
            recomp_runtime.xmm[6].f[lane] = last_position[lane];
        }
    }

    recomp_runtime.registers.ebx = saved_ebx;
    recomp_runtime.registers.ebp = saved_ebp;
    recomp_runtime.registers.esi = saved_esi;
    recomp_runtime.registers.edi = saved_edi;
    kernel_return_caller_cleanup(0u);
}

/* Shared body of 0x00144940 (bone_segment_distance): computes squared XZ
   distance from query (x, z) to the stage edge segment, writing the exact
   stack frame words below entry_esp and returning the double result. */
static double bone_segment_distance_body(
    uint32_t table_sel,
    uint32_t query_addr,
    uint32_t entry_esp,
    uint32_t saved_esi,
    uint32_t saved_ebp,
    uint32_t *out_eax)
{
    const uint32_t table_addr = table_sel == 0u ? GUEST_STAGE_TABLE_0 : GUEST_STAGE_TABLE_1;
    const uint32_t verts_addr = *recomp_memory_u32(table_addr + 4u);
    const uint32_t pair_addr = *recomp_memory_u32(query_addr + 0x10u);
    const uint32_t idx0 = (uint32_t)*recomp_memory_u16(pair_addr);
    const uint32_t idx1 = (uint32_t)*recomp_memory_u16(pair_addr + 2u);
    const uint32_t v0_addr = verts_addr + idx0 * 12u;
    const uint32_t v1_addr = verts_addr + idx1 * 12u;
    const float qx = game_guest_read_f32(query_addr);
    const float qz = game_guest_read_f32(query_addr + 4u);
    const float v0x = game_guest_read_f32(v0_addr);
    const float v0z = game_guest_read_f32(v0_addr + 8u);
    const float v1x = game_guest_read_f32(v1_addr);
    const float v1z = game_guest_read_f32(v1_addr + 8u);
    float dx0, dz0, ex, ez, dot0;

    *recomp_memory_u32(entry_esp - 0x24u) = saved_esi;

    dz0 = qz - v0z;
    ez = v1z - v0z;
    ex = v1x - v0x;
    dx0 = qx - v0x;
    dot0 = ez * dz0 + ex * dx0;

    game_guest_write_f32(entry_esp - 0x20u, dx0);
    game_guest_write_f32(entry_esp - 0x18u, dz0);
    game_guest_write_f32(entry_esp - 0x10u, ex);
    game_guest_write_f32(entry_esp - 0x08u, ez);
    game_guest_write_f32(entry_esp + 0x04u, dot0);

    /* 0x1449b8: COMISS 0.0f, dot0; JC 0x1449f6 (jumps when 0.0f < dot0 or NaN). */
    if (0.0f >= dot0) {
        const double z2 = game_x87_round((double)dz0 * (double)dz0);
        const double x2 = game_x87_round((double)dx0 * (double)dx0);
        const double sum = game_x87_round(z2 + x2);
        const double bias = game_x87_round((double)dot0 * (double)0.0001f);

        *out_eax = v0_addr;
        return game_x87_round(sum - bias);
    }

    {
        const float dx1 = qx - v1x;
        const float dz1 = qz - v1z;
        const float dot1 = ez * dz1 + ex * dx1;

        game_guest_write_f32(entry_esp - 0x20u, dx1);
        game_guest_write_f32(entry_esp - 0x18u, dz1);
        game_guest_write_f32(entry_esp + 0x04u, dot1);

        /* 0x144a14: COMISS dot1, 0.0f; JC 0x144a4c (jumps when dot1 < 0.0f or NaN). */
        if (dot1 >= 0.0f) {
            const double z2 = game_x87_round((double)dz1 * (double)dz1);
            const double x2 = game_x87_round((double)dx1 * (double)dx1);
            const double sum = game_x87_round(z2 + x2);
            const double bias = game_x87_round((double)dot1 * (double)0.0001f);

            *out_eax = v0_addr;
            return game_x87_round(sum + bias);
        }

        /* Interior projection: run atan2_u16 (0x2836c0) directly in C at the
           exact call depth (entry_esp - 0x30) and mirror its stack frame. */
        {
            const uint32_t atan_esp = entry_esp - 0x30u;
            uint32_t angle;
            uint32_t cos_idx;
            uint32_t sin_idx;
            float cos_val;
            float sin_val;
            float cos_prod;
            double sin_prod;
            double dist;

            *recomp_memory_u32(atan_esp + 4u) = game_f32_to_bits(ex);
            *recomp_memory_u32(atan_esp + 8u) = game_f32_to_bits(ez);
            *recomp_memory_u32(atan_esp) = 0x00144a5bu;
            angle = atan2_u16_body(ex, ez, atan_esp, saved_ebp);

            cos_idx = (angle + 0x4000u) & 0xffffu;
            sin_idx = angle & 0xffffu;
            *recomp_memory_u32(entry_esp - 0x30u) = angle;
            *recomp_memory_u32(entry_esp - 0x34u) = angle;
            *recomp_memory_u32(entry_esp - 0x38u) = 0x00144a71u;

            cos_val = game_guest_read_f32(GUEST_SIN_TABLE + cos_idx * 4u);
            sin_val = game_guest_read_f32(GUEST_SIN_TABLE + sin_idx * 4u);

            cos_prod = (float)game_x87_round((double)cos_val * (double)dx1);
            game_guest_write_f32(entry_esp + 0x04u, cos_prod);

            sin_prod = game_x87_round((double)sin_val * (double)dz1);
            dist = game_x87_round((double)cos_prod - sin_prod);

            recomp_runtime.registers.ecx = cos_idx;
            *out_eax = sin_idx;
            return game_x87_round(dist * dist);
        }
    }
}

/* 0x00144940: cdecl (table_select, query_ptr), returns squared XZ distance
   from query (x, z) to the stage edge segment on x87 ST(0). */
static void bone_segment_distance(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t table_sel = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t query_addr = *recomp_memory_u32(entry_esp + 8u);
    uint32_t out_eax = 0u;

    game_x87_push(bone_segment_distance_body(table_sel, query_addr, entry_esp,
        recomp_runtime.registers.esi, recomp_runtime.registers.ebp, &out_eax));
    kernel_return_caller_cleanup(out_eax);
}

/* 0x00145750: cdecl (table_select, arg1, arg2, query_ptr). Picks the nearest
   matching stage edge entry via 0x144940 (bone_segment_distance) and finishes
   through 0x144a90 (stage_object_distance). */
static void stage_object_pick(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t table_sel = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t arg1 = *recomp_memory_u32(entry_esp + 8u);
    const uint32_t arg2 = *recomp_memory_u32(entry_esp + 12u);
    const uint32_t query_addr = *recomp_memory_u32(entry_esp + 16u);
    const uint32_t table_addr = table_sel == 0u ? GUEST_STAGE_TABLE_0 : GUEST_STAGE_TABLE_1;
    const uint32_t verts_addr = *recomp_memory_u32(table_addr + 4u);
    uint32_t entry_ptr;
    int32_t count;
    uint32_t best_entry = 0u;
    float best_dist = 0.0f;

    /* No vertices, no entries or a non-positive count all return 0. */
    entry_ptr = verts_addr != 0u ? *recomp_memory_u32(table_addr + 8u) : 0u;
    count = entry_ptr != 0u ? (int32_t)*recomp_memory_u32(table_addr) : 0;
    if (count <= 0) {
        kernel_return_caller_cleanup(0u);
        return;
    }

    for (int32_t rem = count; rem > 0; --rem, entry_ptr += 8u) {
        const uint32_t mode = *recomp_memory_u32(query_addr + 0x0cu);
        const uint8_t tag = game_guest_read_u8(entry_ptr + 6u);
        uint32_t dist_eax = 0u;
        float dist;

        if ((mode == 0u || mode == 1u) && (tag < 0x0fu || tag == 0xfeu)) continue;
        if (mode == 2u) {
            const uint32_t tag_arg = (uint32_t)tag;

            recomp_runtime.registers.esp = entry_esp - 0x1cu;
            kernel_call_guest_at(0x001457cfu, 0x00033bc0u, &tag_arg, 1u);
            recomp_runtime.registers.esp = entry_esp;
            if (recomp_runtime.registers.eax != 0u) continue;
        }
        if (mode == 3u && (tag < 0x0fu || tag == 0xfeu)) continue;
        if (mode == 4u && tag == 0x0au) continue;

        *recomp_memory_u32(query_addr + 0x10u) = entry_ptr;
        {
            const uint32_t call_esp = entry_esp - 0x28u;

            *recomp_memory_u32(call_esp + 4u) = table_sel;
            *recomp_memory_u32(call_esp + 8u) = query_addr;
            *recomp_memory_u32(call_esp) = 0x00145804u;
            dist = (float)bone_segment_distance_body(
                table_sel, query_addr, call_esp, entry_ptr, best_entry, &dist_eax);
        }

        if (best_entry == 0u || best_dist > dist) {
            best_dist = dist;
            best_entry = entry_ptr;
        } else if (best_dist == dist) {
            const uint8_t best_tag = game_guest_read_u8(best_entry + 6u);

            if (best_tag < tag) {
                best_entry = entry_ptr;
            }
        }
    }

    if (best_entry == 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }

    *recomp_memory_u32(query_addr + 0x10u) = best_entry;
    {
        const uint32_t finish_args[4] = { table_sel, arg1, arg2, query_addr };

        recomp_runtime.registers.esp = entry_esp - 0x18u;
        kernel_call_guest_at(0x00145873u, 0x00144a90u, finish_args, 4u);
        recomp_runtime.registers.esp = entry_esp;
        kernel_return_caller_cleanup(recomp_runtime.registers.eax);
    }
}

RecompFunction recomp_game_math_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00063630u: return world_matrix_orthonormalize;
    case 0x000636d0u: return node_transform_apply;
    case 0x00063780u: return node_list_transform;
    case 0x00144940u: return bone_segment_distance;
    case 0x00145750u: return stage_object_pick;
    case 0x00283110u: return sincos_f32;
    case 0x00283230u: return sincos_f32_pair;
    case 0x00283370u: return atan_fast;
    case 0x002835b0u: return sin_u16;
    case 0x002835c0u: return cos_u16;
    case 0x002835e0u: return sincos_u16_split;
    case 0x00283610u: return sincos_u16;
    case 0x002836c0u: return atan2_u16;
    case 0x002852c0u: return matrix_stack_rotate_x;
    case 0x00285330u: return matrix_stack_rotate_x_rad;
    case 0x002853e0u: return matrix_stack_rotate_y;
    case 0x00285450u: return matrix_stack_rotate_y_rad;
    case 0x00285500u: return matrix_stack_rotate_z;
    case 0x00285570u: return matrix_stack_rotate_z_rad;
    default: return NULL;
    }
}
