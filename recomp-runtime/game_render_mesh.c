/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled renderer mesh setup, 0x282ef0-0x283c60. Each
   replacement keeps the lifted function's guest RAM writes, register results
   and float rounding, so rollback peers and SyncTest see the same state.

   These are the small vector helpers the renderer walks its mesh and light
   lists with: the reciprocal square root and its square root companion, the
   in-place normalise, the dot and cross products, an in-place "scale to
   length" and the component of a homogeneous vector perpendicular to an axis.
   The x87 routines return their result on the x87 stack, so every replacement
   pushes it there too. The guest keeps 64-bit x87 precision (control word
   0x037f), but a routine may select 24-bit precision, so intermediate x87
   results go through RECOMP_FP_PC exactly as the lifted bodies do.

   Two guest-visible details of these tiny routines are easy to miss. Several
   spill their result, or a saved register, into the frame below the caller's
   stack pointer, and a caller can read that scrap back through a wide copy,
   so the same slots get the same values here. And 0x283c60 moves a whole
   16-byte slot, whose fourth lane it neither writes nor initialises. */
#include "game_decomp_abi.h"

/* Guest 0.0f at 0x3c2a10 (f32_zero) in the folded .rdata pool; constant data,
   so this is a cache of it. game_rsqrt_refined() carries 0x444d20 (0.5f) and
   0x444d40 (1.5f). */
#define RENDER_F32_ZERO 0.0f

/* Guest vector layouts: the mesh and light data are plain float triples
   passed by pointer, and 0x283c60 moves a whole 16-byte slot. */
typedef struct RenderVec3 {
    float x;
    float y;
    float z;
} RenderVec3;

typedef struct RenderVec4 {
    float x;
    float y;
    float z;
    float w;
} RenderVec4;

static RenderVec3 *guest_vec3(uint32_t address)
{
    return (RenderVec3 *)(void *)game_guest_memory(address, sizeof(RenderVec3));
}

static RenderVec4 *guest_vec4(uint32_t address)
{
    return (RenderVec4 *)(void *)game_guest_memory(address, sizeof(RenderVec4));
}

/* EAX after the original's UCOMISS value, 0.0f; LAHF: only AH changes. */
static uint32_t lahf_after_zero_compare(uint32_t eax, float value)
{
    return game_set_ah(eax, game_ucomiss_ah(value, RENDER_F32_ZERO));
}

/* 0x282f50's body with ESP = `entry` at its first instruction: float in,
   reciprocal square root out on the x87 stack. A zero input returns positive
   zero instead of dividing by it. The original keeps a nonzero result in its
   frame, over the ECX it saved, and a caller can read that scrap back. */
static float fast_rsqrt_at(uint32_t entry)
{
    const float value = game_guest_read_f32(entry + 4u);

    *recomp_memory_u32(entry - 4u) = recomp_runtime.registers.ebp;
    *recomp_memory_u32(entry - 8u) = recomp_runtime.registers.ecx;
    recomp_runtime.registers.eax =
        lahf_after_zero_compare(recomp_runtime.registers.eax, value);
    if (value == RENDER_F32_ZERO) {
        game_x87_push((double)RENDER_F32_ZERO);
        return RENDER_F32_ZERO;
    }
    {
        const float result = game_rsqrt_refined(value);

        game_guest_write_f32(entry - 8u, result);
        game_x87_push((double)result);
        return result;
    }
}

static void render_fast_rsqrt(void)
{
    (void)fast_rsqrt_at(recomp_runtime.registers.esp);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x282ef0's body with ESP = `entry`: the same estimate times its input. The
   original spills a nonzero result into its argument slot and reloads it for
   the x87 result, so the slot is written here too. */
static void fast_sqrt_at(uint32_t entry)
{
    const uint32_t argument = entry + 4u;
    const float value = game_guest_read_f32(argument);

    /* PUSH EBP of the original's frame. */
    *recomp_memory_u32(entry - 4u) = recomp_runtime.registers.ebp;
    recomp_runtime.registers.eax =
        lahf_after_zero_compare(recomp_runtime.registers.eax, value);
    if (value == RENDER_F32_ZERO) {
        game_x87_push((double)RENDER_F32_ZERO);
        return;
    }
    {
        const float rooted = game_rsqrt_refined(value) * value;

        game_guest_write_f32(argument, rooted);
        game_x87_push((double)rooted);
    }
}

static void render_fast_sqrt(void)
{
    fast_sqrt_at(recomp_runtime.registers.esp);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* The shared tail of 0x283780 and 0x283b20: PUSH ECX, spill the squared
   length over it, CALL 0x282ef0, then POP ECX, which reloads that slot after
   the callee may have stored its root there. */
static void sqrt_squared_length_tail(float length_squared, uint32_t return_address)
{
    const uint32_t stack = recomp_runtime.registers.esp;

    game_guest_write_f32(stack - 4u, length_squared);
    *recomp_memory_u32(stack - 8u) = return_address;
    fast_sqrt_at(stack - 8u);
    recomp_runtime.registers.ecx = game_guest_read_u32(stack - 4u);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void render_vec3_distance(void)
{
    /* 0x283780: distance between the vectors at ECX and EDX, on the x87
       stack; the squares are summed z, y, x. */
    const RenderVec3 a = *guest_vec3(recomp_runtime.registers.ecx);
    const RenderVec3 b = *guest_vec3(recomp_runtime.registers.edx);
    const float dz = a.z - b.z;
    const float dy = a.y - b.y;
    const float dx = a.x - b.x;

    sqrt_squared_length_tail((dz * dz + dy * dy) + dx * dx, 0x002837c4u);
}

static void render_vec3_length(void)
{
    /* 0x283b20: length of the vector at ECX, on the x87 stack. */
    const RenderVec3 v = *guest_vec3(recomp_runtime.registers.ecx);

    sqrt_squared_length_tail((v.x * v.x + v.y * v.y) + v.z * v.z, 0x00283b56u);
}

static void render_vec3_normalize_return_length(void)
{
    /* 0x2837d0: normalises the vector at ECX in place and leaves its length on
       the x87 stack. It scales by the refined reciprocal square root r and
       returns 1 / r, all in x87 precision. A squared length that is not above
       zero (or NaN) is left alone and returned as is. ECX comes back as the
       squared length, which the original spills over the ECX it pushed. */
    const uint32_t stack = recomp_runtime.registers.esp;
    RenderVec3 *vector = guest_vec3(recomp_runtime.registers.ecx);
    const float length_squared =
        (vector->x * vector->x + vector->y * vector->y) + vector->z * vector->z;
    const uint32_t length_squared_bits = game_f32_to_bits(length_squared);

    /* PUSH ECX, PUSH ESI, then the spill over the saved ECX. */
    game_guest_write_f32(stack - 4u, length_squared);
    *recomp_memory_u32(stack - 8u) = recomp_runtime.registers.esi;
    if (length_squared > RENDER_F32_ZERO) {
        /* MOV EAX, PUSH EAX, CALL 0x282f50: the callee sees ECX still holding
           the vector pointer and saves it. */
        double r;
        double length;
        double scaled_y;
        double scaled_z;
        uint32_t top;

        recomp_runtime.registers.eax = length_squared_bits;
        game_guest_write_f32(stack - 12u, length_squared);
        *recomp_memory_u32(stack - 16u) = 0x00283815u;
        r = (double)fast_rsqrt_at(stack - 16u);
        length = game_x87_round(1.0 / r);
        vector->x = (float)game_x87_round(r * (double)vector->x);
        scaled_y = game_x87_round(r * (double)vector->y);
        vector->y = (float)scaled_y;
        scaled_z = game_x87_round(r * (double)vector->z);
        vector->z = (float)scaled_z;

        /* FXCH moves 1 / r into r's slot, the net result; the popped r*z and
           r*y stay in the slots below it. */
        top = recomp_runtime.fpu_top;
        recomp_runtime.fpu_stack[top] = length;
        recomp_runtime.fpu_stack[(top - 1u) & 7u] = scaled_z;
        recomp_runtime.fpu_stack[(top - 2u) & 7u] = scaled_y;
    } else {
        game_x87_push((double)length_squared);
    }
    recomp_runtime.registers.ecx = length_squared_bits;
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void render_vec3_length_squared_x87(void)
{
    /* 0x283b60: squared length of the vector at ECX on the x87 stack,
       ((x*x + y*y) + z*z) in x87 precision. The original loads z, y, x and
       pops down to the sum, so the dead slots below the new top keep x, y, the
       sum and z*z. */
    const RenderVec3 v = *guest_vec3(recomp_runtime.registers.ecx);
    const double x = (double)v.x;
    const double y = (double)v.y;
    const double z = (double)v.z;
    const double xx = game_x87_round(x * x);
    const double yy = game_x87_round(y * y);
    const double zz = game_x87_round(z * z);
    const double sum = game_x87_round(game_x87_round(xx + yy) + zz);
    const uint32_t top = (recomp_runtime.fpu_top - 1u) & 7u;

    recomp_runtime.fpu_top = top;
    recomp_runtime.fpu_stack[top] = sum;
    recomp_runtime.fpu_stack[(top - 1u) & 7u] = y;
    recomp_runtime.fpu_stack[(top - 2u) & 7u] = x;
    recomp_runtime.fpu_stack[(top - 3u) & 7u] = sum;
    recomp_runtime.fpu_stack[(top - 4u) & 7u] = zz;
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void render_vec4_copy(void)
{
    /* 0x283a90: copies the 16 bytes at EDX to ECX. */
    RenderVec4 value = *guest_vec4(recomp_runtime.registers.edx);

    *guest_vec4(recomp_runtime.registers.ecx) = value;
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void render_matrix_copy(void)
{
    /* 0x283760: copies the 4x4 at EDX to ECX, reading all of it first. */
    float matrix[16];

    memcpy(matrix, game_guest_memory(recomp_runtime.registers.edx, sizeof matrix),
        sizeof matrix);
    memcpy(game_guest_memory(recomp_runtime.registers.ecx, sizeof matrix), matrix,
        sizeof matrix);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

static void render_vec3_normalize(void)
{
    /* 0x283840: normalises the vector ECX points at, in place. A vector of
       zero (or NaN) squared length is left alone, as the original's
       comiss/jbe is, but its squared length is still spilled into the frame
       first. */
    const uint32_t stack = recomp_runtime.registers.esp;
    RenderVec3 *vector = guest_vec3(recomp_runtime.registers.ecx);
    const float xx = vector->x * vector->x;
    const float yy = vector->y * vector->y;
    const float zz = vector->z * vector->z;
    const float length_squared = (xx + yy) + zz;

    /* PUSH ECX, PUSH ESI, then the length spill over the saved ECX. */
    game_guest_write_f32(stack - 4u, length_squared);
    *recomp_memory_u32(stack - 8u) = recomp_runtime.registers.esi;
    if (length_squared > RENDER_F32_ZERO) {
        const float inv_length = game_rsqrt_refined(length_squared);
        const double scale = (double)inv_length;
        const float x = (float)game_x87_round(scale * (double)vector->x);
        const float y = (float)game_x87_round(scale * (double)vector->y);
        const float z = (float)game_x87_round(scale * (double)vector->z);

        /* The inlined call's frame: PUSH EAX, the return address, then the
           callee's PUSH EBP and its result spill. */
        game_guest_write_f32(stack - 12u, length_squared);
        *recomp_memory_u32(stack - 16u) = 0x00283885u;
        *recomp_memory_u32(stack - 20u) = recomp_runtime.registers.ebp;
        game_guest_write_f32(stack - 24u, inv_length);
        vector->x = x;
        vector->y = y;
        vector->z = z;
    }
    kernel_return_caller_cleanup(0u);
}

static void render_vec3_dot(void)
{
    /* 0x283aa0: dot product of the vectors in ECX and EDX, accumulated z, y, x
       and left on the x87 stack. */
    const float *left = (const float *)(const void *)game_guest_memory(
        recomp_runtime.registers.ecx, 3u * sizeof(float));
    const float *right = (const float *)(const void *)game_guest_memory(
        recomp_runtime.registers.edx, 3u * sizeof(float));

    game_x87_push(game_dot3(left, right));
    kernel_return_caller_cleanup(0u);
}

static void render_vec3_cross(void)
{
    /* 0x283ac0: cdecl (const vec3 *left, const vec3 *right, vec3 *out);
       out = left x right. Each lane is computed from memory, so an out vector
       that aliases an input behaves as the original does. */
    const uint32_t stack = recomp_runtime.registers.esp;
    const float *left = (const float *)(const void *)game_guest_memory(
        game_guest_read_u32(stack + 4u), 3u * sizeof(float));
    const float *right = (const float *)(const void *)game_guest_memory(
        game_guest_read_u32(stack + 8u), 3u * sizeof(float));
    float *out = (float *)(void *)game_guest_memory(
        game_guest_read_u32(stack + 12u), 3u * sizeof(float));

    game_vec3_cross(left, right, out);
    kernel_return_caller_cleanup(0u);
}

static void render_vec3_set_length(void)
{
    /* 0x283b80: cdecl (vec3 *vector, float length); scales the vector in
       place to the given length. A zero or NaN squared length leaves it
       alone. The original spills that length over its first argument slot. */
    const uint32_t stack = recomp_runtime.registers.esp;
    RenderVec3 *vector = guest_vec3(game_guest_read_u32(stack + 4u));
    const float length = game_guest_read_f32(stack + 8u);
    const float xx = vector->x * vector->x;
    const float yy = vector->y * vector->y;
    const float zz = vector->z * vector->z;
    const float length_squared = (xx + yy) + zz;

    game_guest_write_f32(stack + 4u, length_squared);
    *recomp_memory_u32(stack - 4u) = recomp_runtime.registers.esi;
    if (length_squared > RENDER_F32_ZERO) {
        const float inv_length = game_rsqrt_refined(length_squared);
        const double scale = game_x87_round(
            (double)inv_length * (double)length);
        const float x = (float)game_x87_round(scale * (double)vector->x);
        const float y = (float)game_x87_round(scale * (double)vector->y);
        const float z = (float)game_x87_round(scale * (double)vector->z);

        /* The inlined call's frame: PUSH EAX, the return address, then the
           callee's PUSH EBP and its result spill. */
        game_guest_write_f32(stack - 8u, length_squared);
        *recomp_memory_u32(stack - 12u) = 0x00283bc6u;
        *recomp_memory_u32(stack - 16u) = recomp_runtime.registers.ebp;
        game_guest_write_f32(stack - 20u, inv_length);
        vector->x = x;
        vector->y = y;
        vector->z = z;
    }
    kernel_return_caller_cleanup(0u);
}

static void render_vec4_remove_axis(void)
{
    /* 0x283c60: cdecl (vec4 *out, const vec4 *point, const vec4 *axis);
       removes the axis component of point: out = point - axis * (point . axis
       / axis . axis). A zero dot product or axis copies point. The original
       spells the scaled axis into a 16-byte aligned slot in its own frame and
       subtracts the whole slot, so out->w is point->w minus whatever that
       slot's fourth float held; the slot is rebuilt at the same guest address
       so the guest sees the same stack contents and the same out->w. */
    const uint32_t stack = recomp_runtime.registers.esp;
    const uint32_t out_address = game_guest_read_u32(stack + 4u);
    const uint32_t point_address = game_guest_read_u32(stack + 8u);
    const uint32_t axis_address = game_guest_read_u32(stack + 12u);
    const RenderVec4 point = *guest_vec4(point_address);
    const RenderVec4 axis = *guest_vec4(axis_address);
    const float axis_xx = axis.x * axis.x;
    const float axis_yy = axis.y * axis.y;
    const float axis_zz = axis.z * axis.z;
    const float axis_squared = (axis_xx + axis_yy) + axis_zz;
    const float dot = ((point.z * axis.z) + (point.y * axis.y)) +
        (point.x * axis.x);

    /* PUSH EBP of the original's frame, in both paths. */
    *recomp_memory_u32(stack - 4u) = recomp_runtime.registers.ebp;
    if (dot != RENDER_F32_ZERO && axis_squared != RENDER_F32_ZERO) {
        const float ratio = dot / axis_squared;
        /* MOV EBP,ESP; AND ESP,-16; SUB ESP,16: the slot the original
           subtracts from point. */
        const uint32_t slot_address = ((stack - 4u) & 0xfffffff0u) - 16u;
        float *slot = (float *)(void *)game_guest_memory(slot_address, 16u);
        RenderVec4 *out = guest_vec4(out_address);
        const float stale = slot[3];

        slot[0] = axis.x * ratio;
        slot[1] = axis.y * ratio;
        slot[2] = axis.z * ratio;
        out->x = point.x - slot[0];
        out->y = point.y - slot[1];
        out->z = point.z - slot[2];
        out->w = point.w - stale;
    } else if (point_address != out_address) {
        *guest_vec4(out_address) = point;
    }
    kernel_return_caller_cleanup(0u);
}

RecompFunction recomp_render_mesh_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00282ef0u: return render_fast_sqrt;
    case 0x00282f50u: return render_fast_rsqrt;
    case 0x00283760u: return render_matrix_copy;
    case 0x00283780u: return render_vec3_distance;
    case 0x002837d0u: return render_vec3_normalize_return_length;
    case 0x00283840u: return render_vec3_normalize;
    case 0x00283a90u: return render_vec4_copy;
    case 0x00283aa0u: return render_vec3_dot;
    case 0x00283ac0u: return render_vec3_cross;
    case 0x00283b20u: return render_vec3_length;
    case 0x00283b60u: return render_vec3_length_squared_x87;
    case 0x00283b80u: return render_vec3_set_length;
    case 0x00283c60u: return render_vec4_remove_axis;
    default: return NULL;
    }
}
