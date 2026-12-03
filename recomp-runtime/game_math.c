/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled skeleton and bone math: 0x63630, 0x636d0, 0x63780 and
   0x144940. Each replacement keeps the lifted function's guest RAM writes,
   leftover stack frames, register results and float rounding, so rollback
   peers and SyncTest see the same state. */
#include "game_decomp.h"
#include "kernel_abi.h"
#include "recomp_types.h"

#include <string.h>

/* recomp_types.h maps the guest register names onto the runtime and points
   memcpy/memset at the guest-memory copies the generated code needs; this file
   reads the registers through their runtime fields and copies host pointers,
   so drop both sets of macros before the first definition. */
#undef memcpy
#undef memset
#undef eax
#undef ecx
#undef edx
#undef ebx
#undef esi
#undef edi
#undef esp
#undef ebp
#undef g_esp
#undef g_ebp
#undef g_seh_ebp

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

/* Host pointer to a guest RAM span. The generated code reaches RAM through a
   flat mapping; take the runtime's inlined path, falling back to the checked
   one so write watches, access logs and pending device writes still see the
   access when they are on. */
static inline uint8_t *guest_bytes(uint32_t address, size_t width)
{
    uint8_t *ram = recomp_memory_ram(address, width);

    return ram != NULL ? ram : recomp_memory(address, width);
}

static inline double math_x87_round(double value)
{
    return (recomp_runtime.fpu_control_word & 0x300u) != 0u
        ? value
        : recomp_fp_round24(value);
}

/* 0x00282f50: fast reciprocal square root (RSQRTSS + one Newton step), using
   the runtime's portable Intel RSQRTSS estimate for positive inputs. */
static inline float math_rsqrtf(float x)
{
    const float est = recomp_rsqrtss(x);
    float term = x * est;

    term = term * est;
    term = term * est;
    term = term * 0.5f;
    return (est * 1.5f) - term;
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
    memcpy(v, guest_bytes(vec_addr, sizeof v), sizeof v);
    /* Exact 0x283844..0x283868 order: (x*x + y*y) + z*z. */
    len2 = (v[0] * v[0] + v[1] * v[1]) + v[2] * v[2];
    memcpy(&len2_bits, &len2, sizeof len2_bits);

    *recomp_memory_u32(s - 4u) = len2_bits;
    *recomp_memory_u32(s - 8u) = cur_esi;
    recomp_runtime.registers.ecx = len2_bits;

    if (len2 > 0.0f) {
        const float rsqrt = math_rsqrtf(len2);
        const double r = (double)rsqrt;
        uint32_t rsqrt_bits;
        double scaled_y;
        double scaled_z;
        const uint32_t top = recomp_runtime.fpu_top;

        memcpy(&rsqrt_bits, &rsqrt, sizeof rsqrt_bits);
        *recomp_memory_u32(s - 12u) = len2_bits;
        *recomp_memory_u32(s - 16u) = 0x00283885u;
        *recomp_memory_u32(s - 20u) = cur_ebp;
        *recomp_memory_u32(s - 24u) = rsqrt_bits;

        v[0] = (float)math_x87_round(r * (double)v[0]);
        scaled_y = math_x87_round(r * (double)v[1]);
        v[1] = (float)scaled_y;
        scaled_z = math_x87_round(r * (double)v[2]);
        v[2] = (float)scaled_z;
        memcpy(guest_bytes(vec_addr, sizeof v), v, sizeof v);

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
    memcpy(src, guest_bytes(src_addr, sizeof src), sizeof src);
    memcpy(axis, guest_bytes(axis_addr, sizeof axis), sizeof axis);

    dot = (src[2] * axis[2] + src[1] * axis[1]) + src[0] * axis[0];
    len2 = (axis[0] * axis[0] + axis[1] * axis[1]) + axis[2] * axis[2];
    if (dot == 0.0f || len2 == 0.0f) {
        if (src_addr != dst_addr) {
            memcpy(guest_bytes(dst_addr, sizeof src), src, sizeof src);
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
        memcpy(guest_bytes(scratch, 3u * sizeof(float)), proj, 3u * sizeof(float));
        memcpy(&proj[3], guest_bytes(scratch + 12u, sizeof(float)), sizeof(float));

        for (lane = 0u; lane < 4u; ++lane) {
            out[lane] = src[lane] - proj[lane];
        }
        memcpy(guest_bytes(dst_addr, sizeof out), out, sizeof out);
        recomp_runtime.registers.eax = scratch;
        recomp_runtime.registers.ecx = dst_addr;
        recomp_runtime.registers.edx = src_addr;
    }
}

/* Shared float4 projection: the world position picks up the translation row
   (0x284260 and 0x636d0's position), the world direction does not. The guest
   computes ((row0*x + row1*y) + (row2*z + row3)), so the grouping is kept. */
static void matrix_project_point(
    const float rows[4][4], float x, float y, float z, float out[4])
{
    unsigned lane;

    for (lane = 0; lane < 4u; ++lane) {
        out[lane] = (rows[0][lane] * x + rows[1][lane] * y) +
            (rows[2][lane] * z + rows[3][lane]);
    }
}

static void matrix_project_direction(
    const float rows[4][4], float x, float y, float z, float out[4])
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
    uint8_t *store = guest_bytes(GUEST_NODE_POSITION, 2u * sizeof(float) * 4u);

    memcpy(store, position, sizeof(float) * 4u);
    memcpy(store + sizeof(float) * 4u, direction, sizeof(float) * 4u);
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

    memcpy(rows, guest_bytes(GUEST_WORLD_MATRIX, sizeof rows), sizeof rows);
    memcpy(&node, guest_bytes(recomp_runtime.registers.eax, sizeof node),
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

    memcpy(dir, guest_bytes(dir_addr, sizeof dir), sizeof dir);
    for (row = 0u; row < 4u; ++row) {
        float basis[3][4];
        float out[4];
        unsigned lane;

        memcpy(basis, guest_bytes(GUEST_BASIS_MATRICES + row * 0x40u, sizeof basis),
            sizeof basis);
        for (lane = 0u; lane < 4u; ++lane) {
            float value = basis[0][lane] * dir[0];

            value = value + basis[1][lane] * dir[1];
            out[lane] = value + basis[2][lane] * dir[2];
        }
        memcpy(guest_bytes(GUEST_WORLD_MATRIX + row * 0x10u, sizeof out), out, sizeof out);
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
            memcpy(rows, guest_bytes(GUEST_WORLD_MATRIX, sizeof rows), sizeof rows);

            out_ptr = *recomp_memory_u32(cursor);
            cursor += 4u;
            for (;;) {
                NodeRecord node;
                float position[4];
                float direction[4];

                memcpy(&node, guest_bytes(node_ptr, sizeof node), sizeof node);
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
                    uint8_t *dst = guest_bytes(out_ptr, 6u * sizeof(float));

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

/* 0x00144940: cdecl (table_select, query_ptr), returns squared XZ distance
   from query (x, z) to the stage edge segment on x87 ST(0). Overwrites arg1
   with its dot / projection scratch and reproduces the original stack frame,
   x87 double-precision arithmetic and NaN branch conditions. */
static void bone_segment_distance(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t table_sel = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t query_addr = *recomp_memory_u32(entry_esp + 8u);
    const uint32_t table_addr = table_sel == 0u ? GUEST_STAGE_TABLE_0 : GUEST_STAGE_TABLE_1;
    const uint32_t verts_addr = *recomp_memory_u32(table_addr + 4u);
    const uint32_t pair_addr = *recomp_memory_u32(query_addr + 0x10u);
    const uint32_t idx0 = (uint32_t)*recomp_memory_u16(pair_addr);
    const uint32_t idx1 = (uint32_t)*recomp_memory_u16(pair_addr + 2u);
    const uint32_t v0_addr = verts_addr + idx0 * 12u;
    const uint32_t v1_addr = verts_addr + idx1 * 12u;
    float qx, qz, v0x, v0z, v1x, v1z;
    float dx0, dz0, ex, ez, dot0;
    uint32_t new_top;

    memcpy(&qx, guest_bytes(query_addr, sizeof qx), sizeof qx);
    memcpy(&qz, guest_bytes(query_addr + 4u, sizeof qz), sizeof qz);
    memcpy(&v0x, guest_bytes(v0_addr, sizeof v0x), sizeof v0x);
    memcpy(&v0z, guest_bytes(v0_addr + 8u, sizeof v0z), sizeof v0z);
    memcpy(&v1x, guest_bytes(v1_addr, sizeof v1x), sizeof v1x);
    memcpy(&v1z, guest_bytes(v1_addr + 8u, sizeof v1z), sizeof v1z);

    *recomp_memory_u32(entry_esp - 0x24u) = recomp_runtime.registers.esi;

    dz0 = qz - v0z;
    ez = v1z - v0z;
    ex = v1x - v0x;
    dx0 = qx - v0x;
    dot0 = ez * dz0 + ex * dx0;

    memcpy(guest_bytes(entry_esp - 0x20u, 4u), &dx0, 4u);
    memcpy(guest_bytes(entry_esp - 0x18u, 4u), &dz0, 4u);
    memcpy(guest_bytes(entry_esp - 0x10u, 4u), &ex, 4u);
    memcpy(guest_bytes(entry_esp - 0x08u, 4u), &ez, 4u);
    memcpy(guest_bytes(entry_esp + 0x04u, 4u), &dot0, 4u);

    /* 0x1449b8: COMISS 0.0f, dot0; JC 0x1449f6 (jumps when 0.0f < dot0 or NaN). */
    if (0.0f >= dot0) {
        const double z2 = math_x87_round((double)dz0 * (double)dz0);
        const double x2 = math_x87_round((double)dx0 * (double)dx0);
        const double sum = math_x87_round(z2 + x2);
        const double bias = math_x87_round((double)dot0 * (double)0.0001f);
        const double result = math_x87_round(sum - bias);

        new_top = (recomp_runtime.fpu_top - 1u) & 7u;
        recomp_runtime.fpu_top = new_top;
        recomp_runtime.fpu_stack[new_top] = result;
        kernel_return_caller_cleanup(v0_addr);
        return;
    }

    {
        const float dx1 = qx - v1x;
        const float dz1 = qz - v1z;
        const float dot1 = ez * dz1 + ex * dx1;

        memcpy(guest_bytes(entry_esp - 0x20u, 4u), &dx1, 4u);
        memcpy(guest_bytes(entry_esp - 0x18u, 4u), &dz1, 4u);
        memcpy(guest_bytes(entry_esp + 0x04u, 4u), &dot1, 4u);

        /* 0x144a14: COMISS dot1, 0.0f; JC 0x144a4c (jumps when dot1 < 0.0f or NaN). */
        if (dot1 >= 0.0f) {
            const double z2 = math_x87_round((double)dz1 * (double)dz1);
            const double x2 = math_x87_round((double)dx1 * (double)dx1);
            const double sum = math_x87_round(z2 + x2);
            const double bias = math_x87_round((double)dot1 * (double)0.0001f);
            const double result = math_x87_round(sum + bias);

            new_top = (recomp_runtime.fpu_top - 1u) & 7u;
            recomp_runtime.fpu_top = new_top;
            recomp_runtime.fpu_stack[new_top] = result;
            kernel_return_caller_cleanup(v0_addr);
            return;
        }

        /* Interior projection: call guest atan2_u16 (0x2836c0) at exact stack
           depth so its RCPSS polynomial and spills stay identical, then read
           cos/sin straight from the 65536-entry sine table at 0xe65f68. */
        {
            uint32_t atan_args[2];
            uint32_t angle;
            uint32_t cos_idx;
            uint32_t sin_idx;
            float cos_val;
            float sin_val;
            float cos_prod;
            double sin_prod;
            double dist;
            double result;

            memcpy(&atan_args[0], &ex, 4u);
            memcpy(&atan_args[1], &ez, 4u);
            recomp_runtime.registers.esp = entry_esp - 0x24u;
            kernel_call_guest_at(0x00144a5bu, 0x002836c0u, atan_args, 2u);
            recomp_runtime.registers.esp = entry_esp;
            angle = recomp_runtime.registers.eax;

            cos_idx = (angle + 0x4000u) & 0xffffu;
            sin_idx = angle & 0xffffu;
            *recomp_memory_u32(entry_esp - 0x30u) = angle;
            *recomp_memory_u32(entry_esp - 0x34u) = angle;
            *recomp_memory_u32(entry_esp - 0x38u) = 0x00144a71u;

            memcpy(&cos_val, guest_bytes(GUEST_SIN_TABLE + cos_idx * 4u, 4u), 4u);
            memcpy(&sin_val, guest_bytes(GUEST_SIN_TABLE + sin_idx * 4u, 4u), 4u);

            cos_prod = (float)math_x87_round((double)cos_val * (double)dx1);
            memcpy(guest_bytes(entry_esp + 0x04u, 4u), &cos_prod, 4u);

            sin_prod = math_x87_round((double)sin_val * (double)dz1);
            dist = math_x87_round((double)cos_prod - sin_prod);
            result = math_x87_round(dist * dist);

            new_top = (recomp_runtime.fpu_top - 1u) & 7u;
            recomp_runtime.fpu_top = new_top;
            recomp_runtime.fpu_stack[new_top] = result;
            recomp_runtime.registers.ecx = cos_idx;
            kernel_return_caller_cleanup(sin_idx);
        }
    }
}

RecompFunction recomp_game_math_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00063630u: return world_matrix_orthonormalize;
    case 0x000636d0u: return node_transform_apply;
    case 0x00063780u: return node_list_transform;
    case 0x00144940u: return bone_segment_distance;
    default: return NULL;
    }
}
