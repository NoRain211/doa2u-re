/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter pose, skeleton and stage geometry: 0x1fef0,
   0x2daa0, 0x2e040, 0x2e1c0, 0x2e640, 0x4bfe0 and 0x4c4d0. Each replacement
   keeps the lifted function's guest RAM writes, register results and float
   rounding, so rollback peers and SyncTest see the same state. */
#include "game_decomp.h"
#include "kernel_abi.h"
#include "recomp_types.h"

#include <math.h>
#include <string.h>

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

static inline uint8_t *fast_mem(uint32_t address, size_t width)
{
    uint8_t *ram = recomp_memory_ram(address, width);

    return ram != NULL ? ram : recomp_memory(address, width);
}

/* 0x282f50: fast reciprocal square root (RSQRTSS + one Newton step). */
static inline float pose_rsqrtf(float x)
{
    float est;
    float term;

    if (x == 0.0f) return 0.0f;
    est = recomp_rsqrtss(x);
    term = x * est;
    term = term * est;
    term = term * est;
    term = term * 0.5f;
    return (est * 1.5f) - term;
}

/* 0x282ef0: fast square root (x * rsqrt(x)), matching the lifted body bit
   for bit via the runtime's portable Intel RSQRTSS estimate. */
static inline float pose_sqrtf(float x)
{
    float est;
    float term;

    if (x == 0.0f) return 0.0f;
    est = recomp_rsqrtss(x);
    term = x * est;
    term = term * est;
    term = term * est;
    term = term * 0.5f;
    return ((est * 1.5f) - term) * x;
}

/* 0x283780: Euclidean distance between two vec3s (z, y, x sum order). */
static inline float pose_vec3_distance(const float a[3], const float b[3])
{
    const float dz = a[2] - b[2];
    const float dy = a[1] - b[1];
    const float dx = a[0] - b[0];

    return pose_sqrtf((dz * dz + dy * dy) + dx * dx);
}

/* The guest stores its floats as little-endian x86 bytes; copy a cell in and
   out of the block instead of aliasing it through a float pointer. */
static float guest_float_load(const uint8_t *block, unsigned index)
{
    float value;

    memcpy(&value, block + index * sizeof value, sizeof value);
    return value;
}

static void guest_float_store(uint8_t *block, unsigned index, float value)
{
    memcpy(block + index * sizeof value, &value, sizeof value);
}

/* ── guest float arithmetic ──────────────────────────────────────────────
   The lifted runtime keeps the guest x87 registers as doubles and rounds every
   arithmetic result under the control word's precision bits. The game runs the
   default double-precision word, where this is the identity; it stays here so
   a peer that changed the word still matches the lifted bodies. */
static double x87_round(double value)
{
    const double magnitude = fabs(value);
    int exponent;

    if ((recomp_runtime.fpu_control_word & 0x300u) != 0u) return value;
    if ((magnitude <= 3.4028234663852886e38 && magnitude >= 1.1754943508222875e-38) ||
        magnitude == 0.0 || value != value || magnitude == INFINITY) {
        return (double)(float)value;
    }
    value = frexp(value, &exponent);
    return ldexp((double)(float)value, exponent);
}

/* 0x283aa0: the guest's vec3 dot product. x87 multiplies and adds the three
   terms in z, y, x order, and every product and sum is its own rounding. */
static double dot3(const float *a, const float *b)
{
    const double zz = x87_round((double)a[2] * (double)b[2]);
    const double yy = x87_round((double)a[1] * (double)b[1]);
    const double xx = x87_round((double)a[0] * (double)b[0]);

    return x87_round(x87_round(zz + yy) + xx);
}

/* 0x283ac0: cross(a, b, out) writes a x b with single-precision products, in
   the guest's operand order. */
static void vec3_cross(const float *a, const float *b, float *out)
{
    out[0] = b[2] * a[1] - b[1] * a[2];
    out[1] = b[0] * a[2] - a[0] * b[2];
    out[2] = a[0] * b[1] - b[0] * a[1];
}

/* 0x282ef0: the CRT's fast sqrtf, rsqrtss plus one correction step. Call the
   guest body so the approximation is the one every peer produces; it takes one
   float argument on the stack and returns the result in st(0). */
static float guest_sqrtf(uint32_t return_address, float value)
{
    uint32_t argument;
    unsigned top;
    float result;

    memcpy(&argument, &value, sizeof argument);
    kernel_call_guest_at(return_address, 0x00282ef0u, &argument, 1u);
    top = recomp_runtime.fpu_top;
    result = (float)recomp_runtime.fpu_stack[top];
    recomp_runtime.fpu_top = (top + 1u) & 7u;
    return result;
}

/* CVTTSS2SI: truncate toward zero; NaN and out of range give the integer
   indefinite value, exactly as recomp_types.h MMX_CVT_F2I does. */
static int32_t truncate_to_int(float value)
{
    if (!(value >= -2147483648.0f && value < 2147483648.0f)) return INT32_MIN;
    return (int32_t)value;
}

/* ── 0x1fef0: MT19937 next 32-bit draw ───────────────────────────────────
   The state block holds the 624-word MT array followed by the draws left before
   the reload and the guest address of the next word. __fastcall, the state
   pointer arrives in ecx; ret 0, result in eax. */
typedef struct Mt19937State {
    uint32_t state[624]; /* +0x000 */
    uint32_t left;       /* +0x9c0: draws left before the reload */
    uint32_t cursor;     /* +0x9c4: guest address of the next word */
} Mt19937State;

static uint32_t mt_next_u32_body(void)
{
    const uint32_t object = recomp_runtime.registers.ecx;
    Mt19937State *mt = (Mt19937State *)recomp_memory(object, sizeof *mt);
    const uint32_t left = mt->left - 1u;
    uint32_t cursor;
    uint32_t value;

    mt->left = left;
    /* 0x1fef0: PUSH ESI, which stays below ESP after the return. */
    *recomp_memory_u32(recomp_runtime.registers.esp - 4u) = recomp_runtime.registers.esi;
    if (left == 0u) {
        /* The reload rewrites the array, the counter and the cursor. */
        const uint32_t entry = recomp_runtime.registers.esp;

        recomp_runtime.registers.ecx = object;
        recomp_runtime.registers.esp = entry - 4u;
        kernel_call_guest_at(0x0001ff00u, 0x0001fe30u, NULL, 0u);
        recomp_runtime.registers.esp = entry;
        mt = (Mt19937State *)recomp_memory(object, sizeof *mt);
    }
    cursor = mt->cursor;
    value = *recomp_memory_u32(cursor);
    mt->cursor = cursor + 4u;

    value ^= value >> 11;
    value ^= (value & 0xff3a58adu) << 7;
    value ^= (value & 0xffffdf8cu) << 15;
    return (value >> 18) ^ value;
}

/* ── 0x4c4d0: pose constraint "keep the position out of a circle" ────────
   One handler of the pose constraint list at 0x64c79c. The axis index says
   which component the circle is perpendicular to; that component is clamped to
   [low, high] first, then the two plane offsets and the clamped one are pushed
   out to the radius. Besides the position it leaves a stack image later code
   can read: the axis offset over its second argument slot, its saved
   registers, the two plane offsets, the distance, and the sqrt call's argument
   and return address. Returns 1 when it moved the point. cdecl,
   (float *position, params *), ret 0. */
typedef struct PoseCircleConstraint {
    float axis;    /* +0x00: 0, 1 or 2, read through cvttss2si */
    float centre1; /* +0x04: plane offset of the "across1" component */
    float centre2; /* +0x08: plane offset of the "across2" component */
    float radius;  /* +0x0c */
    float low;     /* +0x10: lower bound of the axis component */
    float high;    /* +0x14: upper bound of the axis component */
} PoseCircleConstraint;

static uint32_t pose_circle_constraint_body(void)
{
    uint8_t *const position = recomp_memory(kernel_arg(1u), 3u * sizeof(float));
    PoseCircleConstraint *const circle =
        (PoseCircleConstraint *)recomp_memory(kernel_arg(2u), sizeof *circle);
    const int axis = truncate_to_int(circle->axis);
    /* Which component is the axis, and which two are the circle's plane. */
    const unsigned normal = axis == 0 ? 0u : axis == 1 ? 1u : 2u;
    const unsigned across1 = axis == 0 ? 2u : 0u;
    const unsigned across2 = axis == 0 ? 1u : axis == 1 ? 2u : 1u;
    const float offset1 = guest_float_load(position, across1) - circle->centre1;
    const float offset2 = guest_float_load(position, across2) - circle->centre2;
    float offset_normal = 0.0f;
    float length2;
    float distance;
    float scale;

    if (guest_float_load(position, normal) > circle->high) {
        offset_normal = guest_float_load(position, normal) - circle->high;
    } else if (circle->low > guest_float_load(position, normal)) {
        offset_normal = guest_float_load(position, normal) - circle->low;
    }

    /* 0x4c4d0: SUB ESP,0xc then PUSH EBX, EBP, ESI, EDI; the plane offsets
       go to the frame, the axis offset over the params argument. */
    {
        const uint32_t entry = recomp_runtime.registers.esp;
        uint32_t *const frame = (uint32_t *)(void *)recomp_memory(entry - 0x1cu, 0x1cu);
        uint32_t bits;

        frame[3] = recomp_runtime.registers.ebx;
        frame[2] = recomp_runtime.registers.ebp;
        frame[1] = recomp_runtime.registers.esi;
        frame[0] = recomp_runtime.registers.edi;
        memcpy(&frame[5], &offset1, sizeof offset1);
        memcpy(&frame[6], &offset2, sizeof offset2);
        memcpy(&bits, &offset_normal, sizeof bits);
        *recomp_memory_u32(entry + 8u) = bits;

        length2 = offset_normal * offset_normal + offset2 * offset2 + offset1 * offset1;
        recomp_runtime.registers.esp = entry - 0x1cu;
        distance = guest_sqrtf(0x0004c585u, length2);
        recomp_runtime.registers.esp = entry;
        memcpy(&frame[4], &distance, sizeof distance); /* FSTP [ESP+0x14] */
    }
    if (!(circle->radius > distance)) return 0u;
    scale = 1.0f;
    if (distance != 0.0f) scale = (circle->radius - distance) / distance;

    guest_float_store(position, across1,
        scale * offset1 + guest_float_load(position, across1));
    guest_float_store(position, normal,
        scale * offset_normal + guest_float_load(position, normal));
    guest_float_store(position, across2,
        scale * offset2 + guest_float_load(position, across2));
    return 1u;
}

/* ── the pose matrix stack the constraint list works in ──────────────────
   The game keeps the current 4x4 at 0xea6080 and points transform through it.
   Two parallel bone-matrix tables give the two directions: the forward ones at
   0x849e40 (bones 0x80 and up) and *0x80b7a0 (bones below 0x80), the inverse
   ones at 0x84a0c0 and *0x850504. */
#define POSE_MATRIX_CURRENT 0x00ea6080u

/* 0x283ea0: make the matrix at "source" the current one. */
static void pose_matrix_select(uint8_t bone, int inverse)
{
    uint32_t matrix;

    if ((bone & 0x80u) != 0u) {
        matrix = 0x40u * (uint32_t)(bone - 0x80u) +
                 (inverse ? 0x0084a0c0u : 0x00849e40u);
    } else {
        const uint32_t base =
            *recomp_memory_u32(inverse ? 0x00850504u : 0x0080b7a0u);
        matrix = base + 0x40u * (uint32_t)bone;
    }
    recomp_guest_memcpy(POSE_MATRIX_CURRENT, matrix, 0x40u);
}

/* 0x2842c0: transform the point at "point" into four lanes at "out" with the
   current matrix. Each lane is ((m0*x + m1*y) + (m2*z + m3)). */
static void pose_transform_point(const float *point, float *out)
{
    const uint8_t *const matrix =
        recomp_memory(POSE_MATRIX_CURRENT, 16u * sizeof(float));
    const float x = point[0];
    const float y = point[1];
    const float z = point[2];

    for (unsigned lane = 0u; lane < 4u; ++lane) {
        const float along_x = guest_float_load(matrix, lane) * x;
        const float along_y = guest_float_load(matrix, 4u + lane) * y;
        const float along_z = guest_float_load(matrix, 8u + lane) * z;
        const float offset = guest_float_load(matrix, 12u + lane);

        out[lane] = (along_x + along_y) + (along_z + offset);
    }
}

/* ── 0x4bfe0: apply a fighter's pose constraint list to a position ───────
   The list is an array of 0x1c-byte commands: byte +0 names the bone matrix the
   command works in, +1 indexes the handler table at 0x64c79c, and +4..+0x1b is
   the handler's parameter block; a +1 of 0xff ends the list. A run of commands
   sharing a matrix has the point transformed into that bone's space, each
   handler edits it there, and the point is transformed back before the next
   matrix starts. When anything ran, *arg4 receives the moved point minus
   *arg3. cdecl, (list, unused, float *position, float *delta), ret 0. */
static uint32_t fighter_pose_constraints_apply_body(void)
{
    const uint32_t esp_in = recomp_runtime.registers.esp;
    const uint32_t list = kernel_arg(1u);
    const uint32_t position_address = kernel_arg(3u);
    const uint32_t delta_address = kernel_arg(4u);
    const uint8_t *const position =
        recomp_memory(position_address, 3u * sizeof(float));
    uint8_t *const delta = recomp_memory(delta_address, 3u * sizeof(float));
    /* The handlers edit the bone-local point through guest memory, so it lives
       in a scratch block below our frame, where the original kept its own. */
    const uint32_t local_address = esp_in - 0x30u;
    uint8_t *const local =
        recomp_memory(local_address, 4u * sizeof(float));
    float local_point[4];
    float world[4]; /* x, y, z and the transform's unused fourth lane */
    uint32_t command;
    uint8_t matrix_id = 0xffu;
    uint32_t changed = 0u;

    if (list == 0u) return 0u;
    world[0] = guest_float_load(position, 0u) + guest_float_load(delta, 0u);
    world[1] = guest_float_load(position, 1u) + guest_float_load(delta, 1u);
    world[2] = guest_float_load(position, 2u) + guest_float_load(delta, 2u);
    if (*(const uint8_t *)recomp_memory(list + 1u, 1u) == 0xffu) return 0u;

    command = list;
    recomp_runtime.registers.esp = local_address;
    for (;;) {
        const uint8_t *const entry = recomp_memory(command, 2u);
        const uint32_t handler =
            *recomp_memory_u32(0x0064c79cu + 4u * (uint32_t)entry[1]);
        const uint32_t handler_args[2] = {local_address, command + 4u};
        int last;

        if (entry[0] != matrix_id) {
            matrix_id = entry[0];
            pose_matrix_select(matrix_id, 0);
            pose_transform_point(world, local_point);
            memcpy(local, local_point, sizeof local_point);
            changed = 0u;
        }
        kernel_call_guest_at(0x0004c094u, handler, handler_args, 2u);
        changed |= recomp_runtime.registers.eax;

        command += 0x1cu;
        last = *(const uint8_t *)recomp_memory(command + 1u, 1u) == 0xffu;
        if (last || (changed != 0u &&
                     *(const uint8_t *)recomp_memory(command, 1u) != matrix_id)) {
            /* Leave this bone's space with its inverse matrix. */
            pose_matrix_select(matrix_id, 1);
            memcpy(local_point, local, sizeof local_point);
            pose_transform_point(local_point, world);
        }
        if (last) break;
    }
    recomp_runtime.registers.esp = esp_in;

    guest_float_store(delta, 0u, world[0] - guest_float_load(position, 0u));
    guest_float_store(delta, 1u, world[1] - guest_float_load(position, 1u));
    guest_float_store(delta, 2u, world[2] - guest_float_load(position, 2u));
    return 0u;
}

/* ── 0x2daa0: 4-point Lagrange interpolation ─────────────────────────────
   Reads {y0, y1, y2, y3, x1, x2, t} (with implicit x0 = 0.0, x3 = 1.0) from
   arg1, evaluates the cubic Lagrange polynomial in exact SSE single-precision
   order, writes its stack frame (including overwriting arg1 with the result),
   and pushes the result onto x87 ST(0). cdecl, 1 pointer arg, ret 0. */
static float stage_lagrange_interp4_eval(const float params[7], float *out_last_den)
{
    const float ys[4] = { params[0], params[1], params[2], params[3] };
    const float xs[4] = { 0.0f, params[4], params[5], 1.0f };
    const float t = params[6];
    float sum = 0.0f;
    float last_den = 1.0f;

    for (unsigned i = 0u; i < 4u; ++i) {
        float num = 1.0f;
        float den = 1.0f;

        if (i != 0u) {
            num = t;
            den = xs[i];
        }
        if (i != 1u) {
            num = (t - xs[1]) * num;
            den = (xs[i] - xs[1]) * den;
        }
        if (i != 2u) {
            num = (t - xs[2]) * num;
            den = (xs[i] - xs[2]) * den;
        }
        if (i != 3u) {
            num = (t - 1.0f) * num;
            den = (xs[i] - 1.0f) * den;
        }
        last_den = den;
        /* UCOMISS 0.0f, den; LAHF; TEST AH,0x44; JNP skip -> skips iff den == 0.0f. */
        if (!(den == 0.0f)) {
            sum = ((ys[i] * num) / den) + sum;
        }
    }
    if (out_last_den != NULL) *out_last_den = last_den;
    return sum;
}

/* Preserve LAHF's AH flags from UCOMISS 0.0f, last_den, including the
   always-set EFLAGS bit 1 (0x02) that the lifter emits for LAHF. */
static uint8_t stage_lagrange_interp4_lahf(float last_den)
{
    uint8_t ah = 0x02u;

    if (last_den != last_den) ah |= 0x45u;
    else if (0.0f < last_den) ah |= 0x01u;
    else if (0.0f == last_den) ah |= 0x40u;
    return ah;
}

static void stage_lagrange_interp4(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t arg_addr = *recomp_memory_u32(entry_esp + 4u);
    float params[7];
    float xs[4];
    float ys[4];
    float sum;
    float last_den = 1.0f;
    uint32_t new_top;
    uint32_t eax_val;
    uint8_t ah;

    memcpy(params, fast_mem(arg_addr, sizeof params), sizeof params);
    ys[0] = params[0];
    ys[1] = params[1];
    ys[2] = params[2];
    ys[3] = params[3];
    xs[0] = 0.0f;
    xs[1] = params[4];
    xs[2] = params[5];
    xs[3] = 1.0f;

    *recomp_memory_u32(entry_esp - 0x24u) = recomp_runtime.registers.esi;
    memcpy(fast_mem(entry_esp - 0x20u, sizeof xs), xs, sizeof xs);
    memcpy(fast_mem(entry_esp - 0x10u, sizeof ys), ys, sizeof ys);

    sum = stage_lagrange_interp4_eval(params, &last_den);

    memcpy(fast_mem(entry_esp + 4u, sizeof sum), &sum, sizeof sum);
    new_top = (recomp_runtime.fpu_top - 1u) & 7u;
    recomp_runtime.fpu_top = new_top;
    recomp_runtime.fpu_stack[new_top] = (double)sum;

    ah = stage_lagrange_interp4_lahf(last_den);
    eax_val = (recomp_runtime.registers.eax & 0xffff00ffu) | ((uint32_t)ah << 8);
    recomp_runtime.registers.ecx = 4u;
    recomp_runtime.registers.edx = arg_addr;
    kernel_return_caller_cleanup(eax_val);
}

/* ── 0x2dbe0: evaluate a 3D stage curve at curve->t (offset 0x58) ─────────
   Calls 0x2daa0 (stage_lagrange_interp4) once per xyz axis over the four
   control points at +0x00, +0x10, +0x20, +0x30 with knots (+0x50, +0x54) and
   parameter +0x58, storing the result into +0x40..+0x48. Mirrors both
   0x2dbe0's 7-float params block / saved regs and the final 0x2daa0 frame and
   register results (EAX/ECX/EDX) so rollback snapshots stay bit-exact. */
static void stage_curve_eval_at(
    uint32_t curve_addr,
    uint32_t eval_esp,
    uint32_t saved_ebx,
    uint32_t saved_esi,
    uint32_t saved_edi)
{
    const uint32_t params_addr = eval_esp - 0x1cu;
    const uint32_t call_esp = eval_esp - 0x30u;
    float p0[3], p1[3], p2[3], p3[3];
    float knots[3];
    float out[3];
    float last_params[7] = {0};
    float last_den = 1.0f;

    memcpy(p0, fast_mem(curve_addr + 0x00u, sizeof p0), sizeof p0);
    memcpy(p1, fast_mem(curve_addr + 0x10u, sizeof p1), sizeof p1);
    memcpy(p2, fast_mem(curve_addr + 0x20u, sizeof p2), sizeof p2);
    memcpy(p3, fast_mem(curve_addr + 0x30u, sizeof p3), sizeof p3);
    memcpy(knots, fast_mem(curve_addr + 0x50u, sizeof knots), sizeof knots);

    for (unsigned axis = 0u; axis < 3u; ++axis) {
        const float params[7] = {
            p0[axis], p1[axis], p2[axis], p3[axis],
            knots[0], knots[1], knots[2]
        };

        out[axis] = stage_lagrange_interp4_eval(params, &last_den);
        if (axis == 2u) {
            memcpy(last_params, params, sizeof last_params);
        }
    }
    memcpy(fast_mem(curve_addr + 0x40u, sizeof out), out, sizeof out);

    /* Reproduce the guest stack frame left by 0x2dbe0 and its final (axis=2)
       call to 0x2daa0 at call_esp = eval_esp - 0x30. */
    {
        const float xs[4] = {0.0f, last_params[4], last_params[5], 1.0f};
        const float ys[4] = {last_params[0], last_params[1], last_params[2], last_params[3]};

        memcpy(fast_mem(params_addr, sizeof last_params), last_params, sizeof last_params);
        *recomp_memory_u32(eval_esp - 0x20u) = saved_ebx;
        *recomp_memory_u32(eval_esp - 0x24u) = saved_esi;
        *recomp_memory_u32(eval_esp - 0x28u) = saved_edi;
        memcpy(fast_mem(eval_esp - 0x2cu, sizeof out[2]), &out[2], sizeof out[2]);
        *recomp_memory_u32(call_esp) = 0x0002dc57u;
        *recomp_memory_u32(call_esp - 0x24u) = curve_addr + 0x38u;
        memcpy(fast_mem(call_esp - 0x20u, sizeof xs), xs, sizeof xs);
        memcpy(fast_mem(call_esp - 0x10u, sizeof ys), ys, sizeof ys);
    }

    /* 0x2dc3d loads EAX = params_addr before calling 0x2daa0, which updates AH
       via LAHF and leaves ECX = 4 and EDX = params_addr. */
    {
        const uint8_t ah = stage_lagrange_interp4_lahf(last_den);

        recomp_runtime.registers.eax = (params_addr & 0xffff00ffu) | ((uint32_t)ah << 8);
        recomp_runtime.registers.ecx = 4u;
        recomp_runtime.registers.edx = params_addr;
    }
}

static void stage_curve_eval(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t curve_addr = *recomp_memory_u32(entry_esp + 4u);

    stage_curve_eval_at(
        curve_addr,
        entry_esp,
        recomp_runtime.registers.ebx,
        recomp_runtime.registers.esi,
        recomp_runtime.registers.edi);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* ── 0x2dc70: subdivide a 3D stage curve and invoke its segment callback ─
   Steps t = i / steps for i = 1..steps-1 via 0x2dbe0, calling
   cb(&prev, &cur, user) at curve+0x60 for each segment and once more to p3. */
static void stage_curve_subdivide(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t curve_addr = *recomp_memory_u32(entry_esp + 4u);
    const uint32_t cb_addr = *recomp_memory_u32(curve_addr + 0x60u);
    const uint32_t cur_addr = entry_esp - 0x20u;
    const uint32_t prev_addr = entry_esp - 0x10u;
    float p0[3];
    float p3[3];
    int32_t steps;

    if (cb_addr == 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }

    memcpy(p0, fast_mem(curve_addr, sizeof p0), sizeof p0);
    memcpy(fast_mem(cur_addr, sizeof p0), p0, sizeof p0);
    memcpy(fast_mem(prev_addr, sizeof p0), p0, sizeof p0);

    steps = (int32_t)*recomp_memory_u32(curve_addr + 0x5cu);
    if (steps == 0) {
        steps = 1;
        *recomp_memory_u32(curve_addr + 0x5cu) = 1u;
    }

    for (int32_t i = 1; i < steps; ++i) {
        const float t = (float)i / (float)steps;
        float pt[3];
        uint32_t cb_args[3];

        memcpy(fast_mem(curve_addr + 0x58u, sizeof t), &t, sizeof t);
        *recomp_memory_u32(entry_esp - 0x24u) = recomp_runtime.registers.esi;
        *recomp_memory_u32(entry_esp - 0x28u) = recomp_runtime.registers.edi;
        *recomp_memory_u32(entry_esp - 0x2cu) = curve_addr;
        *recomp_memory_u32(entry_esp - 0x30u) = 0x0002dce8u;
        stage_curve_eval_at(
            curve_addr,
            entry_esp - 0x30u,
            recomp_runtime.registers.ebx,
            curve_addr,
            (uint32_t)i);
        memcpy(pt, fast_mem(curve_addr + 0x40u, sizeof pt), sizeof pt);
        memcpy(fast_mem(cur_addr, sizeof pt), pt, sizeof pt);

        cb_args[0] = prev_addr;
        cb_args[1] = cur_addr;
        cb_args[2] = *recomp_memory_u32(curve_addr + 0x64u);
        recomp_runtime.registers.esp = entry_esp - 0x2cu;
        kernel_call_guest_at(0x0002dd1au, *recomp_memory_u32(curve_addr + 0x60u),
            cb_args, 3u);
        recomp_runtime.registers.esp = entry_esp;

        memcpy(pt, fast_mem(cur_addr, sizeof pt), sizeof pt);
        memcpy(fast_mem(prev_addr, sizeof pt), pt, sizeof pt);
        steps = (int32_t)*recomp_memory_u32(curve_addr + 0x5cu);
    }

    memcpy(p3, fast_mem(curve_addr + 0x30u, sizeof p3), sizeof p3);
    memcpy(fast_mem(cur_addr, sizeof p3), p3, sizeof p3);
    {
        const uint32_t cb_args[3] = {
            prev_addr,
            cur_addr,
            *recomp_memory_u32(curve_addr + 0x64u)
        };

        recomp_runtime.registers.esp = entry_esp - 0x28u;
        kernel_call_guest_at(0x0002dd7bu, *recomp_memory_u32(curve_addr + 0x60u),
            cb_args, 3u);
        recomp_runtime.registers.esp = entry_esp;
    }
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* ── 0x2e040: ray/segment plane crossing ────────────────────────────────
   Computes normal = normalize(cross(edge_a, edge_b)), plane_d = -dot(plane_pt, normal),
   denom = dot(dir, normal) + plane_d * 0.0f; returns 0 if denom == 0.0f, else
   writes out = start + dir * (0.0f - (dot(start, normal) + plane_d) / denom)
   with out[3] = 1.0f and returns 1. */
static uint32_t segment_triangle_crossing_eval(
    float out[4],
    const float dir[3],
    const float start[3],
    const float edge_a[3],
    const float edge_b[3],
    const float plane_pt[3])
{
    float n[3];
    float len2;
    float plane_d;
    float denom;
    float numer;
    float t;

    vec3_cross(edge_a, edge_b, n);
    /* 0x2837d0: normalize n in place (sum order (x*x + y*y) + z*z, x87 scale). */
    len2 = (n[0] * n[0] + n[1] * n[1]) + n[2] * n[2];
    if (len2 > 0.0f) {
        const double r = (double)pose_rsqrtf(len2);

        n[0] = (float)x87_round(r * (double)n[0]);
        n[1] = (float)x87_round(r * (double)n[1]);
        n[2] = (float)x87_round(r * (double)n[2]);
    }

    plane_d = ((plane_pt[2] * n[2] + plane_pt[1] * n[1]) + plane_pt[0] * n[0]) * (-1.0f);
    denom = ((dir[2] * n[2] + dir[1] * n[1]) + dir[0] * n[0]) + (plane_d * 0.0f);
    if (denom == 0.0f) return 0u;

    numer = ((start[2] * n[2] + start[1] * n[1]) + start[0] * n[0]) + plane_d;
    t = 0.0f - (numer / denom);
    out[0] = dir[0] * t + start[0];
    out[1] = t * dir[1] + start[1];
    out[2] = t * dir[2] + start[2];
    out[3] = 1.0f;
    return 1u;
}

static uint32_t segment_triangle_crossing_body(void)
{
    const uint32_t out_addr = kernel_arg(1u);
    float dir[3], start[3], edge_a[3], edge_b[3], plane_pt[3], out[4];

    memcpy(dir, fast_mem(kernel_arg(2u), sizeof dir), sizeof dir);
    memcpy(start, fast_mem(kernel_arg(3u), sizeof start), sizeof start);
    memcpy(edge_a, fast_mem(kernel_arg(4u), sizeof edge_a), sizeof edge_a);
    memcpy(edge_b, fast_mem(kernel_arg(5u), sizeof edge_b), sizeof edge_b);
    memcpy(plane_pt, fast_mem(kernel_arg(6u), sizeof plane_pt), sizeof plane_pt);

    if (segment_triangle_crossing_eval(out, dir, start, edge_a, edge_b, plane_pt) == 0u) {
        return 0u;
    }
    memcpy(fast_mem(out_addr, sizeof out), out, sizeof out);
    return 1u;
}

/* ── 0x2e1c0: score a segment against one stage triangle ─────────────────
   Rejects a segment whose endpoints are on the same side of the triangle's
   plane, asks 0x2e040 where it crosses, then projects the crossing point onto
   each edge and requires it to end up on the inner side of all three. The
   score is 0.0 when the crossing point is inside the triangle and 1.0 when it
   is not; it is left untouched when there is no crossing at all. The result is
   the crossing count. cdecl, six pointer arguments, ret 0. */
static uint32_t fighter_segment_triangle_score_eval(
    float *out_score,
    const float p2_val[3],
    const float p3_val[3],
    const float v4_val[3],
    const float v5_val[3],
    const float v6_val[3])
{
    const float zero = 0.0f;
    const float one = 1.0f;
    float edge45[3]; /* v5 - v4 */
    float edge46[3]; /* v6 - v4 */
    float normal[3];
    float to_p2[3];
    float to_p3[3];
    float dir[3];
    float crossing[4];
    uint32_t crossings;
    unsigned inside = 0u;

    for (unsigned i = 0u; i < 3u; ++i) {
        edge45[i] = v5_val[i] - v4_val[i];
        edge46[i] = v6_val[i] - v4_val[i];
        to_p2[i] = p2_val[i] - v4_val[i];
        to_p3[i] = p3_val[i] - v4_val[i];
    }
    vec3_cross(edge46, edge45, normal);

    /* The two endpoints must straddle the plane: a positive product means both
       are on the same side, and a NaN (degenerate input) falls through. */
    {
        const float near_side = (float)dot3(normal, to_p2);
        const double far_side = dot3(normal, to_p3);

        if (x87_round(far_side * (double)near_side) > (double)zero) return 0u;
    }

    for (unsigned i = 0u; i < 3u; ++i) {
        dir[i] = p3_val[i] - p2_val[i];
    }
    /* Direct host evaluation skips the dead 0x98-byte guest scratch frame and
       0x2e040 call arguments below ESP; SyncTest masks the active fiber stack
       below ESP and Live rollback hashes fight ranges only. */
    crossings = segment_triangle_crossing_eval(
        crossing, dir, p2_val, edge46, edge45, v4_val);
    if (crossings == 0u) return 0u;

    /* Walk the three edges in order: v4->v5 against v6, v5->v6 against v4 and
       v6->v4 against v5. Project the crossing point onto the edge line and ask
       whether it stops short of the opposite vertex. */
    for (unsigned i = 0u; i < 3u; ++i) {
        const float *base;
        const float *opposite;
        float edge[3];
        float length2;
        float along;
        float step;
        float projected[3];
        float to_opposite[3];
        float to_crossing[3];

        if (i == 0u) {
            base = v4_val;
            opposite = v6_val;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v5_val[k] - v4_val[k];
        } else if (i == 1u) {
            base = v5_val;
            opposite = v4_val;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v6_val[k] - v5_val[k];
        } else {
            base = v6_val;
            opposite = v5_val;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v4_val[k] - v6_val[k];
        }
        length2 = edge[2] * edge[2] + edge[1] * edge[1] + edge[0] * edge[0];
        if (length2 == 0.0f) return 0u;

        along = (((crossing[2] - base[2]) * edge[2]) +
                 ((crossing[1] - base[1]) * edge[1])) +
                ((crossing[0] - base[0]) * edge[0]);
        step = along * (one / length2);
        for (unsigned k = 0u; k < 3u; ++k) {
            projected[k] = edge[k] * step + base[k];
        }
        for (unsigned k = 0u; k < 3u; ++k) {
            to_opposite[k] = opposite[k] - projected[k];
            to_crossing[k] = crossing[k] - projected[k];
        }
        /* Unordered (NaN) counts as outside, as the guest's fcomip does. */
        if (dot3(to_opposite, to_crossing) >= (double)zero) ++inside;
    }

    *out_score = inside == 3u ? 0.0f : one;
    return crossings;
}

static uint32_t fighter_segment_triangle_score_body(void)
{
    uint8_t *const score = fast_mem(kernel_arg(1u), sizeof(float));
    float p2_val[3], p3_val[3], v4_val[3], v5_val[3], v6_val[3];
    float score_val = 0.0f;
    uint32_t crossings;

    memcpy(p2_val, fast_mem(kernel_arg(2u), sizeof p2_val), sizeof p2_val);
    memcpy(p3_val, fast_mem(kernel_arg(3u), sizeof p3_val), sizeof p3_val);
    memcpy(v4_val, fast_mem(kernel_arg(4u), sizeof v4_val), sizeof v4_val);
    memcpy(v5_val, fast_mem(kernel_arg(5u), sizeof v5_val), sizeof v5_val);
    memcpy(v6_val, fast_mem(kernel_arg(6u), sizeof v6_val), sizeof v6_val);

    crossings = fighter_segment_triangle_score_eval(
        &score_val, p2_val, p3_val, v4_val, v5_val, v6_val);
    if (crossings != 0u) {
        guest_float_store(score, 0u, score_val);
    }
    return crossings;
}

/* ── 0x2e640: point-to-triangle distance ────────────────────────────────
   Projects point onto triangle (v0, v1, v2) along its normal via 0x2e040. If
   the projection lies inside all three edges, stores distance(proj, point);
   otherwise tests perpendicular projection onto each outside edge segment,
   falling back to the nearest vertex (capped at sqrt(1e6)). cdecl, five
   pointer arguments (float *out_dist, point, v0, v1, v2), ret 0. */
static uint32_t point_triangle_distance_eval(
    float *out_dist_val,
    const float point[3],
    const float v0[3],
    const float v1[3],
    const float v2[3])
{
    float edge01[3], edge02[3], normal[3], proj[4];
    uint32_t crossings;
    int side_ok[3] = {0, 0, 0};
    unsigned inside = 0u;
    unsigned edge_idx;

    for (unsigned k = 0u; k < 3u; ++k) {
        edge01[k] = v1[k] - v0[k];
        edge02[k] = v2[k] - v0[k];
    }
    vec3_cross(edge01, edge02, normal);

    crossings = segment_triangle_crossing_eval(proj, normal, point, edge01, edge02, v0);
    if (crossings == 0u) return 0u;

    for (unsigned i = 0u; i < 3u; ++i) {
        const float *base;
        const float *opp;
        float edge[3];
        float len2;
        float along;
        float step;
        float on_edge[3];
        float to_opp[3];
        float to_proj[3];

        if (i == 0u) {
            base = v0;
            opp = v2;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v1[k] - v0[k];
        } else if (i == 1u) {
            base = v1;
            opp = v0;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v2[k] - v1[k];
        } else {
            base = v2;
            opp = v1;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v0[k] - v2[k];
        }
        len2 = (edge[2] * edge[2] + edge[1] * edge[1]) + edge[0] * edge[0];
        if (len2 == 0.0f) return 0u;

        along = ((proj[2] - base[2]) * edge[2] + (proj[1] - base[1]) * edge[1]) +
                (proj[0] - base[0]) * edge[0];
        step = along * (1.0f / len2);
        for (unsigned k = 0u; k < 3u; ++k) {
            on_edge[k] = step * edge[k] + base[k];
        }
        for (unsigned k = 0u; k < 3u; ++k) {
            to_opp[k] = opp[k] - on_edge[k];
            to_proj[k] = proj[k] - on_edge[k];
        }
        if (dot3(to_opp, to_proj) >= 0.0) {
            side_ok[i] = 1;
            ++inside;
        }
    }

    if (inside == 3u) {
        *out_dist_val = pose_vec3_distance(proj, point);
        return crossings;
    }

    for (edge_idx = 0u; edge_idx < 3u; ++edge_idx) {
        const float *base;
        float edge[3];
        float len2;
        float t_num;
        float t;

        if (side_ok[edge_idx] != 0) continue;
        if (edge_idx == 0u) {
            base = v0;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v1[k] - v0[k];
        } else if (edge_idx == 1u) {
            base = v1;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v2[k] - v1[k];
        } else {
            base = v2;
            for (unsigned k = 0u; k < 3u; ++k) edge[k] = v0[k] - v2[k];
        }
        len2 = (edge[2] * edge[2] + edge[1] * edge[1]) + edge[0] * edge[0];
        if (len2 == 0.0f) return 0u;

        /* Exact 0x2eb69..0x2eb95 addition order: (z_term + x_term) + y_term. */
        t_num = ((point[2] - base[2]) * edge[2] + (point[0] - base[0]) * edge[0]) +
                (point[1] - base[1]) * edge[1];
        t = t_num / len2;
        if (t >= 0.0f && t <= 1.0f) {
            float closest[3];

            closest[0] = t * edge[0] + base[0];
            closest[1] = t * edge[1] + base[1];
            closest[2] = t * edge[2] + base[2];
            *out_dist_val = pose_vec3_distance(closest, point);
            return crossings;
        }
    }

    /* Neither inside nor projecting onto an outside edge: nearest vertex. */
    {
        const float *const verts[3] = {v0, v1, v2};
        float min_d2 = 1000000.0f;

        for (unsigned k = 0u; k < 3u; ++k) {
            const float dx = verts[k][0] - point[0];
            const float dy = verts[k][1] - point[1];
            const float dz = verts[k][2] - point[2];
            /* Exact 0x2ec70..0x2ec9a order: (dy*dy + dx*dx) + dz*dz. */
            const float d2 = (dy * dy + dx * dx) + dz * dz;

            if (min_d2 > d2) min_d2 = d2;
        }
        *out_dist_val = pose_sqrtf(min_d2);
    }
    return crossings;
}

static uint32_t point_triangle_distance_body(void)
{
    uint8_t *const out_dist = fast_mem(kernel_arg(1u), sizeof(float));
    float point[3], v0[3], v1[3], v2[3];
    float dist_val = 0.0f;
    uint32_t crossings;

    memcpy(point, fast_mem(kernel_arg(2u), sizeof point), sizeof point);
    memcpy(v0, fast_mem(kernel_arg(3u), sizeof v0), sizeof v0);
    memcpy(v1, fast_mem(kernel_arg(4u), sizeof v1), sizeof v1);
    memcpy(v2, fast_mem(kernel_arg(5u), sizeof v2), sizeof v2);

    crossings = point_triangle_distance_eval(&dist_val, point, v0, v1, v2);
    if (crossings != 0u) {
        guest_float_store(out_dist, 0u, dist_val);
    }
    return crossings;
}

/* 0x00284260 exact grouping: ((row0*x + row1*y) + (row2*z + row3)). */
static void pose_transform_point_current(const float mat[16], float v[3])
{
    const float x = v[0];
    const float y = v[1];
    const float z = v[2];

    for (unsigned lane = 0u; lane < 3u; ++lane) {
        v[lane] = (mat[lane] * x + mat[4u + lane] * y) +
                  (mat[8u + lane] * z + mat[12u + lane]);
    }
}

/* ── 0x14a6c0: transform triangle by g_matrix_current and score segment ── */
static void stage_tri_segment_callback(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t ctx_addr = *recomp_memory_u32(entry_esp + 4u);
    float mat[16];
    float v0[3], v1[3], v2[3];
    float p0[3], p1[3];
    float score = 0.0f;
    float best;
    float limit;

    memcpy(mat, fast_mem(0x00ea6080u, sizeof mat), sizeof mat);
    memcpy(v0, fast_mem(*recomp_memory_u32(entry_esp + 8u), sizeof v0), sizeof v0);
    memcpy(v1, fast_mem(*recomp_memory_u32(entry_esp + 12u), sizeof v1), sizeof v1);
    memcpy(v2, fast_mem(*recomp_memory_u32(entry_esp + 16u), sizeof v2), sizeof v2);
    pose_transform_point_current(mat, v0);
    pose_transform_point_current(mat, v1);
    pose_transform_point_current(mat, v2);

    memcpy(p0, fast_mem(*recomp_memory_u32(ctx_addr), sizeof p0), sizeof p0);
    memcpy(p1, fast_mem(*recomp_memory_u32(ctx_addr + 4u), sizeof p1), sizeof p1);

    if (fighter_segment_triangle_score_eval(&score, p0, p1, v0, v1, v2) != 0u) {
        memcpy(fast_mem(entry_esp + 8u, sizeof score), &score, sizeof score);
        memcpy(&best, fast_mem(ctx_addr + 8u, sizeof best), sizeof best);
        if (best > score) {
            best = score;
        }
        memcpy(fast_mem(ctx_addr + 8u, sizeof best), &best, sizeof best);
    }

    memcpy(&best, fast_mem(ctx_addr + 8u, sizeof best), sizeof best);
    memcpy(&limit, fast_mem(ctx_addr + 12u, sizeof limit), sizeof limit);
    kernel_return_caller_cleanup(best > limit ? 1u : 0u);
}

/* ── 0x14a7b0: transform triangle by g_matrix_current and measure point ── */
static void stage_tri_point_callback(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t ctx_addr = *recomp_memory_u32(entry_esp + 4u);
    float mat[16];
    float v0[3], v1[3], v2[3];
    float point[3];
    float dist = 0.0f;
    float best;
    float limit;

    memcpy(mat, fast_mem(0x00ea6080u, sizeof mat), sizeof mat);
    memcpy(v0, fast_mem(*recomp_memory_u32(entry_esp + 8u), sizeof v0), sizeof v0);
    memcpy(v1, fast_mem(*recomp_memory_u32(entry_esp + 12u), sizeof v1), sizeof v1);
    memcpy(v2, fast_mem(*recomp_memory_u32(entry_esp + 16u), sizeof v2), sizeof v2);
    pose_transform_point_current(mat, v0);
    pose_transform_point_current(mat, v1);
    pose_transform_point_current(mat, v2);

    memcpy(point, fast_mem(*recomp_memory_u32(ctx_addr), sizeof point), sizeof point);

    if (point_triangle_distance_eval(&dist, point, v0, v1, v2) != 0u) {
        memcpy(fast_mem(entry_esp + 8u, sizeof dist), &dist, sizeof dist);
        memcpy(&best, fast_mem(ctx_addr + 4u, sizeof best), sizeof best);
        if (best > dist) {
            best = dist;
        }
        memcpy(fast_mem(ctx_addr + 4u, sizeof best), &best, sizeof best);
    }

    memcpy(&best, fast_mem(ctx_addr + 4u, sizeof best), sizeof best);
    memcpy(&limit, fast_mem(ctx_addr + 8u, sizeof limit), sizeof limit);
    kernel_return_caller_cleanup(best > limit ? 1u : 0u);
}

static void mt_next_u32(void)
{
    kernel_return_caller_cleanup(mt_next_u32_body());
}

static void pose_circle_constraint(void)
{
    kernel_return_caller_cleanup(pose_circle_constraint_body());
}

static void segment_triangle_crossing(void)
{
    kernel_return_caller_cleanup(segment_triangle_crossing_body());
}

static void fighter_segment_triangle_score(void)
{
    kernel_return_caller_cleanup(fighter_segment_triangle_score_body());
}

static void point_triangle_distance(void)
{
    kernel_return_caller_cleanup(point_triangle_distance_body());
}

static void fighter_pose_constraints_apply(void)
{
    kernel_return_caller_cleanup(fighter_pose_constraints_apply_body());
}

RecompFunction recomp_fighter_pose_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0001fef0u: return mt_next_u32;
    case 0x0002daa0u: return stage_lagrange_interp4;
    case 0x0002dbe0u: return stage_curve_eval;
    case 0x0002dc70u: return stage_curve_subdivide;
    case 0x0002e040u: return segment_triangle_crossing;
    case 0x0002e1c0u: return fighter_segment_triangle_score;
    case 0x0002e640u: return point_triangle_distance;
    case 0x0004bfe0u: return fighter_pose_constraints_apply;
    case 0x0004c4d0u: return pose_circle_constraint;
    case 0x0014a6c0u: return stage_tri_segment_callback;
    case 0x0014a7b0u: return stage_tri_point_callback;
    default: return NULL;
    }
}
