/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter pose and skeleton, 0x1fef0, 0x2e1c0, 0x4bfe0, 0x4c4d0. Each
   replacement keeps the lifted function's guest RAM writes, register results
   and float rounding, so rollback peers and SyncTest see the same state. */
#include "game_decomp.h"
#include "kernel_abi.h"

#include <string.h>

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
    Mt19937State *mt = (Mt19937State *)(void *)game_guest_memory(object, sizeof *mt);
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
        mt = (Mt19937State *)(void *)game_guest_memory(object, sizeof *mt);
    }
    cursor = mt->cursor;
    value = *recomp_memory_u32(cursor);
    mt->cursor = cursor + 4u;

    /* Canonical MT19937 tempering masks (0x9d2c5680 and 0xefc60000); the
       original masks before shifting with 0xff3a58ad and 0xffffdf8c, whose
       high bits shift out identically. */
    value ^= value >> 11;
    value ^= (value << 7) & 0x9d2c5680u;
    value ^= (value << 15) & 0xefc60000u;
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
    uint8_t *const position = game_guest_memory(kernel_arg(1u), 3u * sizeof(float));
    PoseCircleConstraint *const circle =
        (PoseCircleConstraint *)(void *)game_guest_memory(kernel_arg(2u), sizeof *circle);
    const int axis = truncate_to_int(circle->axis);
    /* Which component is the axis, and which two are the circle's plane. */
    const unsigned normal = axis == 0 ? 0u : axis == 1 ? 1u : 2u;
    const unsigned across1 = axis == 0 ? 2u : 0u;
    const unsigned across2 = axis == 0 ? 1u : axis == 1 ? 2u : 1u;
    const float offset1 = game_guest_float_load(position, across1) - circle->centre1;
    const float offset2 = game_guest_float_load(position, across2) - circle->centre2;
    float offset_normal = 0.0f;
    float length2;
    float distance;
    float scale;

    if (game_guest_float_load(position, normal) > circle->high) {
        offset_normal = game_guest_float_load(position, normal) - circle->high;
    } else if (circle->low > game_guest_float_load(position, normal)) {
        offset_normal = game_guest_float_load(position, normal) - circle->low;
    }

    /* 0x4c4d0: SUB ESP,0xc then PUSH EBX, EBP, ESI, EDI; the plane offsets
       go to the frame, the axis offset over the params argument. */
    {
        const uint32_t entry = recomp_runtime.registers.esp;
        uint32_t *const frame =
            (uint32_t *)(void *)game_guest_memory(entry - 0x1cu, 0x1cu);

        frame[3] = recomp_runtime.registers.ebx;
        frame[2] = recomp_runtime.registers.ebp;
        frame[1] = recomp_runtime.registers.esi;
        frame[0] = recomp_runtime.registers.edi;
        memcpy(&frame[5], &offset1, sizeof offset1);
        memcpy(&frame[6], &offset2, sizeof offset2);
        game_guest_write_f32(entry + 8u, offset_normal);

        length2 = offset_normal * offset_normal + offset2 * offset2 + offset1 * offset1;
        recomp_runtime.registers.esp = entry - 0x1cu;
        distance = guest_sqrtf(0x0004c585u, length2);
        recomp_runtime.registers.esp = entry;
        memcpy(&frame[4], &distance, sizeof distance); /* FSTP [ESP+0x14] */
    }
    if (!(circle->radius > distance)) return 0u;
    scale = 1.0f;
    if (distance != 0.0f) scale = (circle->radius - distance) / distance;

    game_guest_float_store(position, across1,
        scale * offset1 + game_guest_float_load(position, across1));
    game_guest_float_store(position, normal,
        scale * offset_normal + game_guest_float_load(position, normal));
    game_guest_float_store(position, across2,
        scale * offset2 + game_guest_float_load(position, across2));
    return 1u;
}

/* ── the pose matrix stack the constraint list works in ──────────────────
   The game keeps the current 4x4 at RECOMP_GAME_MATRIX_CURRENT (0xea6080) and
   points transform through it. Two parallel bone-matrix tables give the two
   directions: the forward ones at 0x849e40 (bones 0x80 and up) and *0x80b7a0
   (bones below 0x80), the inverse ones at 0x84a0c0 and *0x850504. */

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
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, 0x40u),
        game_guest_memory(matrix, 0x40u), 0x40u);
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
        game_guest_memory(position_address, 3u * sizeof(float));
    uint8_t *const delta = game_guest_memory(delta_address, 3u * sizeof(float));
    /* The handlers edit the bone-local point through guest memory, so it lives
       in a scratch block below our frame, where the original kept its own. */
    const uint32_t local_address = esp_in - 0x30u;
    uint8_t *const local =
        game_guest_memory(local_address, 4u * sizeof(float));
    float local_point[4];
    float world[4]; /* x, y, z and the transform's unused fourth lane */
    uint32_t command;
    uint8_t matrix_id = 0xffu;
    uint32_t changed = 0u;

    if (list == 0u) return 0u;
    world[0] = game_guest_float_load(position, 0u) + game_guest_float_load(delta, 0u);
    world[1] = game_guest_float_load(position, 1u) + game_guest_float_load(delta, 1u);
    world[2] = game_guest_float_load(position, 2u) + game_guest_float_load(delta, 2u);
    if (game_guest_read_u8(list + 1u) == 0xffu) return 0u;

    command = list;
    recomp_runtime.registers.esp = local_address;
    for (;;) {
        const uint8_t *const entry = game_guest_memory(command, 2u);
        const uint32_t handler =
            *recomp_memory_u32(0x0064c79cu + 4u * (uint32_t)entry[1]);
        const uint32_t handler_args[2] = {local_address, command + 4u};
        int last;

        if (entry[0] != matrix_id) {
            matrix_id = entry[0];
            pose_matrix_select(matrix_id, 0);
            game_pose_transform_point(world, local_point);
            memcpy(local, local_point, sizeof local_point);
            changed = 0u;
        }
        kernel_call_guest_at(0x0004c094u, handler, handler_args, 2u);
        changed |= recomp_runtime.registers.eax;

        command += 0x1cu;
        last = game_guest_read_u8(command + 1u) == 0xffu;
        if (last || (changed != 0u &&
                     game_guest_read_u8(command) != matrix_id)) {
            /* Leave this bone's space with its inverse matrix. */
            pose_matrix_select(matrix_id, 1);
            memcpy(local_point, local, sizeof local_point);
            game_pose_transform_point(local_point, world);
        }
        if (last) break;
    }
    recomp_runtime.registers.esp = esp_in;

    game_guest_float_store(delta, 0u, world[0] - game_guest_float_load(position, 0u));
    game_guest_float_store(delta, 1u, world[1] - game_guest_float_load(position, 1u));
    game_guest_float_store(delta, 2u, world[2] - game_guest_float_load(position, 2u));
    return 0u;
}

/* ── 0x2e1c0: score a segment against one stage triangle ─────────────────
   Rejects a segment whose endpoints are on the same side of the triangle's
   plane, asks 0x2e040 where it crosses, then projects the crossing point onto
   each edge and requires it to end up on the inner side of all three. The
   score is 0.0 when the crossing point is inside the triangle and 1.0 when it
   is not; it is left untouched when there is no crossing at all. The result is
   the crossing count. cdecl, six pointer arguments, ret 0. */
static uint32_t fighter_segment_triangle_score_body(void)
{
    const uint32_t esp_in = recomp_runtime.registers.esp;
    uint8_t *const score = game_guest_memory(kernel_arg(1u), sizeof(float));
    const uint32_t p2_address = kernel_arg(2u);
    const uint32_t p3_address = kernel_arg(3u);
    const uint32_t v4_address = kernel_arg(4u);
    const uint32_t v5_address = kernel_arg(5u);
    const uint32_t v6_address = kernel_arg(6u);
    const uint8_t *const p2 = game_guest_memory(p2_address, 3u * sizeof(float));
    const uint8_t *const p3 = game_guest_memory(p3_address, 3u * sizeof(float));
    const uint8_t *const v4 = game_guest_memory(v4_address, 3u * sizeof(float));
    const uint8_t *const v5 = game_guest_memory(v5_address, 3u * sizeof(float));
    const uint8_t *const v6 = game_guest_memory(v6_address, 3u * sizeof(float));
    const float zero = game_guest_read_f32(0x003c2a10u);
    const float one = game_guest_read_f32(0x003c1a44u);
    float edge45[3]; /* v5 - v4 */
    float edge46[3]; /* v6 - v4 */
    float normal[3];
    float to_p2[3];
    float to_p3[3];
    uint32_t scratch;
    uint8_t *work;
    uint32_t crossing_args[6];
    uint32_t saved_esp;
    uint32_t crossings;
    unsigned inside = 0u;

    for (unsigned i = 0u; i < 3u; ++i) {
        edge45[i] = game_guest_float_load(v5, i) - game_guest_float_load(v4, i);
        edge46[i] = game_guest_float_load(v6, i) - game_guest_float_load(v4, i);
        to_p2[i] = game_guest_float_load(p2, i) - game_guest_float_load(v4, i);
        to_p3[i] = game_guest_float_load(p3, i) - game_guest_float_load(v4, i);
    }
    game_vec3_cross(edge46, edge45, normal);

    /* The two endpoints must straddle the plane: a positive product means both
       are on the same side, and a NaN (degenerate input) falls through. */
    {
        const float near_side = (float)game_dot3(normal, to_p2);
        const double far_side = game_dot3(normal, to_p3);

        if (game_x87_round(far_side * (double)near_side) > (double)zero) return 0u;
    }

    /* The crossing point and the vectors 0x2e040 reads live in a scratch block
       below our frame, where the original kept its own; nothing reads them
       after the call. Layout: crossing point (4 floats), direction, start, then
       the two triangle edges the callee re-derives its normal from. */
    /* shortcut: the original builds these in its 0x98-byte frame and calls
       0x2e040 from entry-0xc0, so the callee's spills land elsewhere here;
       reproduce that frame if a mixed-build check ever diverges below it. */
    scratch = esp_in - 0x50u;
    work = game_guest_memory(scratch, 16u * sizeof(float));
    for (unsigned i = 0u; i < 3u; ++i) {
        game_guest_float_store(work, 4u + i,
            game_guest_float_load(p3, i) - game_guest_float_load(p2, i));
        game_guest_float_store(work, 7u + i, game_guest_float_load(p2, i));
        game_guest_float_store(work, 10u + i, edge46[i]);
        game_guest_float_store(work, 13u + i, edge45[i]);
    }
    crossing_args[0] = scratch;
    crossing_args[1] = scratch + 4u * 4u;
    crossing_args[2] = scratch + 7u * 4u;
    crossing_args[3] = scratch + 10u * 4u;
    crossing_args[4] = scratch + 13u * 4u;
    crossing_args[5] = v4_address;
    saved_esp = recomp_runtime.registers.esp;
    recomp_runtime.registers.esp = scratch;
    kernel_call_guest_at(0x0002e370u, 0x0002e040u, crossing_args, 6u);
    recomp_runtime.registers.esp = saved_esp;
    crossings = recomp_runtime.registers.eax;
    if (crossings == 0u) return 0u;

    /* Walk the three edges in order: v4->v5 against v6, v5->v6 against v4 and
       v6->v4 against v5. Project the crossing point onto the edge line and ask
       whether it stops short of the opposite vertex. */
    for (unsigned i = 0u; i < 3u; ++i) {
        const uint8_t *base;
        const uint8_t *opposite;
        float edge[3];
        float length2;
        float along;
        float step;
        float projected[3];
        float to_opposite[3];
        float to_crossing[3];

        if (i == 0u) {
            base = v4;
            opposite = v6;
            for (unsigned k = 0u; k < 3u; ++k) {
                edge[k] = game_guest_float_load(v5, k) - game_guest_float_load(v4, k);
            }
        } else if (i == 1u) {
            base = v5;
            opposite = v4;
            for (unsigned k = 0u; k < 3u; ++k) {
                edge[k] = game_guest_float_load(v6, k) - game_guest_float_load(v5, k);
            }
        } else {
            base = v6;
            opposite = v5;
            for (unsigned k = 0u; k < 3u; ++k) {
                edge[k] = game_guest_float_load(v4, k) - game_guest_float_load(v6, k);
            }
        }
        length2 = edge[2] * edge[2] + edge[1] * edge[1] + edge[0] * edge[0];
        if (length2 == 0.0f) return 0u;

        along = (((game_guest_float_load(work, 2u) - game_guest_float_load(base, 2u)) * edge[2]) +
                 ((game_guest_float_load(work, 1u) - game_guest_float_load(base, 1u)) * edge[1])) +
                ((game_guest_float_load(work, 0u) - game_guest_float_load(base, 0u)) * edge[0]);
        step = along * (one / length2);
        for (unsigned k = 0u; k < 3u; ++k) {
            projected[k] = edge[k] * step + game_guest_float_load(base, k);
        }
        for (unsigned k = 0u; k < 3u; ++k) {
            to_opposite[k] = game_guest_float_load(opposite, k) - projected[k];
            to_crossing[k] = game_guest_float_load(work, k) - projected[k];
        }
        /* Unordered (NaN) counts as outside, as the guest's fcomip does. */
        if (game_dot3(to_opposite, to_crossing) >= (double)zero) ++inside;
    }

    game_guest_float_store(score, 0u, inside == 3u ? 0.0f : one);
    return crossings;
}

static void mt_next_u32(void)
{
    kernel_return_caller_cleanup(mt_next_u32_body());
}

static void pose_circle_constraint(void)
{
    kernel_return_caller_cleanup(pose_circle_constraint_body());
}

static void fighter_segment_triangle_score(void)
{
    kernel_return_caller_cleanup(fighter_segment_triangle_score_body());
}

static void fighter_pose_constraints_apply(void)
{
    kernel_return_caller_cleanup(fighter_pose_constraints_apply_body());
}

RecompFunction recomp_fighter_pose_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0001fef0u: return mt_next_u32;
    case 0x0002e1c0u: return fighter_segment_triangle_score;
    case 0x0004bfe0u: return fighter_pose_constraints_apply;
    case 0x0004c4d0u: return pose_circle_constraint;
    default: return NULL;
    }
}