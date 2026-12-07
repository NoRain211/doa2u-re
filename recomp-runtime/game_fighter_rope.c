/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled cloth distance, floor and twist helpers and the fighter
   rope, 0x4bb60-0x5a241: 0x4bb60 and 0x4ed80 pull cloth nodes to their rest
   distance, 0x4bde0 keeps a strand segment off the floor, 0x4df20 bounds a
   point's twist and reach about a circle, and 0x59c90 simulates one 0xa0-byte
   rope between two bone anchors. A cloth node is 0x40 bytes: position at
   +0x00, velocity at +0x20 (x >= 900.0 pins it), previous position at +0x30.

   Rollback SyncTest hashes guest RAM and later code reads leftover stack, so
   these bodies keep the original's registers, frame, spill slots, each
   callee's ESP and return address, SSE operand order and x87 rounding and
   stale registers. XMM registers are not written back: every caller treats
   them as volatile. */
#include "game_decomp_abi.h"

/* .rdata constants: 900.0 at 0x3c2e60, 1.0 at 0x3c1a44, 0.003 at 0x3c2e88. */
#define CLOTH_PIN_FROZEN 900.0f
#define CLOTH_ONE 1.0f
#define ROPE_FLOOR_BIAS 0.003f

/* Inline 0x282ef0 model for 0x4bb60/0x4ed80 (separate from game_render_mesh.c's
   fast_sqrt_at, which also models LAHF on EAX): writes the argument, return
   address, PUSH EBP, non-zero spill and popped x87 slot without dispatching
   through guest call lookup. Callers of 0x4bb60/0x4ed80 ignore EAX from the
   sqrt because 0x4bb60 returns g_cloth_always_pull and 0x4ed80 sets AH itself. */
static float rope_fast_sqrt_inline(uint32_t slot, uint32_t return_address,
    uint32_t ebp, float value)
{
    const float rooted = game_sqrt_refined(value);

    game_guest_write_f32(slot, value);
    game_guest_write_u32(slot - 4u, return_address);
    game_guest_write_u32(slot - 8u, ebp);
    if (value != 0.0f) game_guest_write_f32(slot, rooted);
    recomp_runtime.fpu_stack[(recomp_runtime.fpu_top - 1u) & 7u] = (double)rooted;
    return rooted;
}

/* FSTP to a float: the popped register keeps the value it last held. */
static float x87_fstp(double value)
{
    const uint32_t top = recomp_runtime.fpu_top;

    recomp_runtime.fpu_stack[top] = value;
    recomp_runtime.fpu_top = (top + 1u) & 7u;
    return (float)value;
}

/* FLD, arithmetic, FSTP: only the register above the top keeps the value. */
static float x87_scratch(double value)
{
    recomp_runtime.fpu_stack[(recomp_runtime.fpu_top - 1u) & 7u] = value;
    return (float)value;
}

/* 0x0004bb60: cdecl (float *q, const float *p, float rest), ret 0. Moves q
   along q - p to the rest distance when it is farther, or whenever
   g_cloth_always_pull is set, and returns that flag in EAX. The distance
   lands over the q argument slot and dx over the p one. "esi" and "ebp" are
   the values the original's PUSH ESI and its sqrt's PUSH EBP save. */
static uint32_t cloth_point_distance_pull_at(uint32_t entry, uint32_t esi,
    uint32_t ebp)
{
    const uint32_t q = game_guest_read_u32(entry + 4u);
    const uint32_t p = game_guest_read_u32(entry + 8u);
    const float rest = game_guest_read_f32(entry + 0x0cu);
    const float dz = game_guest_read_f32(q + 8u) - game_guest_read_f32(p + 8u);
    const float dy = game_guest_read_f32(q + 4u) - game_guest_read_f32(p + 4u);
    const float dx = game_guest_read_f32(q) - game_guest_read_f32(p);
    uint32_t always;
    float distance;
    float denominator;
    float scale;

    /* SUB ESP,8 and PUSH ESI: entry-0xc ESI, -8 dy, -4 dz. */
    game_guest_write_u32(entry - 0x0cu, esi);
    game_guest_write_f32(entry - 4u, dz);
    game_guest_write_f32(entry - 8u, dy);
    game_guest_write_f32(entry + 8u, dx);
    distance = rope_fast_sqrt_inline(entry - 0x10u, 0x0004bbc2u, ebp,
        (dz * dz + dy * dy) + dx * dx);
    game_guest_write_f32(entry + 4u, distance);
    always = game_guest_read_u32(GAME_GUEST_CLOTH_ALWAYS_PULL);
    if (always == 0u && !(distance > rest)) return always;

    always = game_set_ah(always, game_ucomiss_ah(distance, 0.0f));
    denominator = distance == 0.0f ? CLOTH_ONE : distance;
    scale = (denominator - rest) / denominator;
    game_guest_write_f32(q, game_guest_read_f32(q) - scale * dx);
    {
        const float y = game_guest_read_f32(q + 4u) - scale * dy;
        const float z = game_guest_read_f32(q + 8u) - scale * dz;

        game_guest_write_f32(q + 4u, y);
        game_guest_write_f32(q + 8u, z);
    }
    return always;
}

static void cloth_point_distance_pull(void)
{
    kernel_return_caller_cleanup(cloth_point_distance_pull_at(
        recomp_runtime.registers.esp, recomp_runtime.registers.esi,
        recomp_runtime.registers.ebp));
}

/* 0x0004ed80: cdecl (node *grid, int stride, int count, float rest), ret 0.
   One distance pass over "count" 0x40-byte cloth nodes and the node "stride"
   rows below each. Pass 1: once any node is pinned (weight +0x20 at least
   CLOTH_PIN_FROZEN), every later node pulls an unpinned node below it
   with 0x4bb60, and the pass ends there with EAX = 0. Pass 2, when nothing
   is pinned: each pair moves half the correction each way, and EAX is the
   last g_cloth_always_pull read. count <= 0 keeps EAX. The loop counter
   and then the distance land over the grid argument slot, dx over count. */
static void cloth_grid_distance_pass(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t points = game_guest_read_u32(entry + 4u);
    const uint32_t row = game_guest_read_u32(entry + 8u) << 6;
    const int32_t count = (int32_t)game_guest_read_u32(entry + 0x0cu);
    const uint32_t rest_bits = game_guest_read_u32(entry + 0x10u);
    const float rest = game_guest_read_f32(entry + 0x10u);
    uint32_t eax = recomp_runtime.registers.eax;
    uint32_t pinned = 0u;

    /* SUB ESP,8, PUSH EBX, EBP, ESI, EDI; the grid pointer at entry-8. */
    game_guest_write_u32(entry - 0x0cu, recomp_runtime.registers.ebx);
    game_guest_write_u32(entry - 0x10u, recomp_runtime.registers.ebp);
    game_guest_write_u32(entry - 0x14u, recomp_runtime.registers.esi);
    game_guest_write_u32(entry - 0x18u, recomp_runtime.registers.edi);
    game_guest_write_u32(entry - 8u, points);
    if (count <= 0) {
        kernel_return_caller_cleanup(eax);
        return;
    }

    {
        uint32_t node = points;
        uint32_t left = (uint32_t)count;

        game_guest_write_u32(entry + 4u, left);
        while (left != 0u) {
            if (game_guest_read_f32(node + 0x20u) >= CLOTH_PIN_FROZEN) pinned = 1u;
            /* COMISS/JNC: an unordered weight below counts as unpinned. */
            if (pinned != 0u &&
                !(game_guest_read_f32(node + row + 0x20u) >= CLOTH_PIN_FROZEN)) {
                game_guest_write_u32(entry - 0x1cu, rest_bits);
                game_guest_write_u32(entry - 0x20u, node);
                game_guest_write_u32(entry - 0x24u, node + row);
                game_guest_write_u32(entry - 0x28u, 0x0004ede7u);
                recomp_runtime.registers.ecx = node + row;
                /* At the call ESI holds the row step and EBP the count. */
                (void)cloth_point_distance_pull_at(entry - 0x28u, row,
                    (uint32_t)count);
            }
            node += row;
            --left;
            game_guest_write_u32(entry + 4u, left);
        }
        eax = 0u;
    }
    if (pinned != 0u) {
        kernel_return_caller_cleanup(eax);
        return;
    }

    {
        uint32_t a = points;

        for (uint32_t left = (uint32_t)count; left != 0u; --left, a += row) {
            const uint32_t b = a + row;
            const float dz = game_guest_read_f32(b + 8u) - game_guest_read_f32(a + 8u);
            const float dy = game_guest_read_f32(b + 4u) - game_guest_read_f32(a + 4u);
            const float dx = game_guest_read_f32(b) - game_guest_read_f32(a);
            float distance;
            float denominator;
            float scale;
            float sx;
            float sy;
            float sz;

            game_guest_write_f32(entry - 4u, dz);
            game_guest_write_f32(entry - 8u, dy);
            game_guest_write_f32(entry + 0x0cu, dx);
            /* EBP is the pass's down counter at the call. */
            distance = rope_fast_sqrt_inline(entry - 0x1cu, 0x0004ee6bu, left,
                (dz * dz + dy * dy) + dx * dx);
            game_guest_write_f32(entry + 4u, distance);
            eax = game_guest_read_u32(GAME_GUEST_CLOTH_ALWAYS_PULL);
            if (eax == 0u && !(distance > rest)) continue;

            eax = game_set_ah(eax, game_ucomiss_ah(distance, 0.0f));
            denominator = distance == 0.0f ? CLOTH_ONE : distance;
            scale = ((denominator - rest) / denominator) * 0.5f;
            /* Load and store in the original's order: a stride of 0 makes
               the two nodes one. */
            sx = scale * dx;
            game_guest_write_f32(b, game_guest_read_f32(b) - sx);
            sy = scale * dy;
            sz = scale * dz;
            game_guest_write_f32(b + 4u, game_guest_read_f32(b + 4u) - sy);
            game_guest_write_f32(b + 8u, game_guest_read_f32(b + 8u) - sz);
            {
                const float ay = sy + game_guest_read_f32(a + 4u);
                const float ax = game_guest_read_f32(a);
                float az;

                game_guest_write_f32(a + 4u, ay);
                az = game_guest_read_f32(a + 8u);
                game_guest_write_f32(a, ax + sx);
                game_guest_write_f32(a + 8u, az + sz);
            }
        }
    }
    kernel_return_caller_cleanup(eax);
}

/* 0x0004bde0: cdecl (float *v, float base_y, float floor_y, float length),
   ret 0. Clamps v.y to [-length, length]; when base_y + v.y is under the
   floor, the segment is turned to reach floor_y: straight up when the rise
   exceeds its length, else v.y becomes 0 (x = 1 when x and z are both 0),
   0x283b80 scales v to sqrt(|length^2 - rise^2|) and v.y takes the rise.
   The rise lands over the length argument slot and |length^2 - rise^2| over
   the v one. EAX is untouched unless 0x283b80 runs. */
static void fighter_segment_keep_above_floor(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t v = game_guest_read_u32(entry + 4u);
    const float base_y = game_guest_read_f32(entry + 8u);
    const float floor_y = game_guest_read_f32(entry + 0x0cu);
    const float length = game_guest_read_f32(entry + 0x10u);
    float rise;
    float spread;

    game_guest_write_u32(entry - 4u, recomp_runtime.registers.esi); /* PUSH ESI */
    if (game_guest_read_f32(v + 4u) > length) {
        game_guest_write_f32(v + 4u, length);
    } else if ((0.0f - length) > game_guest_read_f32(v + 4u)) {
        game_guest_write_f32(v + 4u, 0.0f - length);
    }
    if (!(floor_y > base_y + game_guest_read_f32(v + 4u))) goto done;

    rise = floor_y - base_y;
    game_guest_write_f32(entry + 0x10u, rise);
    if (floor_y > base_y && rise > length) {
        game_guest_write_f32(v, 0.0f);
        game_guest_write_f32(v + 8u, 0.0f);
        game_guest_write_f32(v + 4u, length);
        goto done;
    }
    {
        const float x = game_guest_read_f32(v);

        game_guest_write_f32(v + 4u, 0.0f);
        /* UCOMISS/JP: only an ordered zero x and z pick the x axis. */
        if (x == 0.0f && game_guest_read_f32(v + 8u) == 0.0f) game_guest_write_f32(v, CLOTH_ONE);
    }
    spread = length * length - rise * rise;
    if (!(spread > 0.0f)) spread = 0.0f - spread;
    game_guest_write_f32(entry + 4u, spread);
    {
        const uint32_t saved_esi = recomp_runtime.registers.esi;
        /* MOV EAX,[ESP+8], then the sqrt's LAHF after UCOMISS x, 0.0. */
        const uint32_t ah = spread != spread ? 0x47u : spread == 0.0f ? 0x42u : 0x02u;
        uint32_t arguments[2];
        float rooted;

        recomp_runtime.registers.eax = (game_f32_to_bits(spread) & 0xffff00ffu) | (ah << 8);
        rooted = rope_fast_sqrt_inline(entry - 8u, 0x0004beb1u,
            recomp_runtime.registers.ebp, spread);
        game_guest_write_f32(entry - 8u, rooted); /* FSTP [ESP] */
        arguments[0] = v;
        arguments[1] = game_f32_to_bits(rooted);
        recomp_runtime.registers.esi = v;
        (void)game_call_from(0x0004bebau, entry - 4u, GAME_FN_VEC3_SET_LENGTH,
            recomp_runtime.registers.ecx, recomp_runtime.registers.edx,
            arguments, 2u);
        recomp_runtime.registers.esi = saved_esi;
    }
    game_guest_write_f32(v + 4u, rise);
done:
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x0004df20: cdecl (const config *, uint32 angle, const float *base,
   float *out), ret 0. config: {int axes; float centre_a, centre_b; int
   max_twist; float radius, max_radius}. axes 0, 1 and 2 pick the (a, b)
   components (z, y), (x, z) and (x, y); any other value makes the original
   index with the base pointer and an unwritten stack word, reproduced here.
   The point base + out is taken relative to the circle point at "angle"
   (cos_u16/sin_u16 times radius, plus the centre). When its atan2_u16 angle
   strays past +-max_twist from "angle" it is rotated back by the excess, and
   when its length exceeds max_radius - radius it is scaled down; either
   change rewrites out[a] and out[b]. EAX = out then, else 0. The callee-saved
   registers hold the original's values across each guest call, so callees
   save the same words. */
static void cloth_twist_limit(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t config = game_guest_read_u32(entry + 4u);
    const uint32_t angle = game_guest_read_u32(entry + 8u);
    const uint32_t base = game_guest_read_u32(entry + 0x0cu);
    const uint32_t out = game_guest_read_u32(entry + 0x10u);
    const uint32_t kind = game_guest_read_u32(config);
    const uint32_t saved_ebx = recomp_runtime.registers.ebx;
    const uint32_t saved_esi = recomp_runtime.registers.esi;
    const uint32_t saved_edi = recomp_runtime.registers.edi;
    const uint32_t saved_ebp = recomp_runtime.registers.ebp;
    uint32_t first;
    uint32_t second;
    uint32_t eax;
    uint32_t limit;
    uint32_t diff;
    uint32_t twist;
    uint32_t result;
    float centre_x;
    float centre_z;
    float ex;
    float ez;
    float x;
    float z;
    float length;
    float span;
    double value;

    /* SUB ESP,0x14, PUSH EBP, PUSH ESI; the changed flag at entry-0x10 and
       the second axis at entry-0x14. */
    game_guest_write_u32(entry - 0x18u, saved_ebp);
    game_guest_write_u32(entry - 0x1cu, saved_esi);
    game_guest_write_u32(entry - 0x10u, 0u);
    switch (kind) {
    case 0u: first = 2u; second = 1u; eax = 0u; break;
    case 1u: first = 0u; second = 2u; eax = 0u; break;
    case 2u: first = 0u; second = 1u; eax = 0u; break;
    default:
        first = base;
        second = game_guest_read_u32(entry - 0x14u);
        eax = kind - 2u;
        break;
    }
    if (kind <= 2u) game_guest_write_u32(entry - 0x14u, second);
    game_guest_write_u32(entry - 0x20u, saved_ebx); /* PUSH EBX */
    game_guest_write_u32(entry - 0x24u, saved_edi); /* PUSH EDI */
    recomp_runtime.registers.eax = eax;
    recomp_runtime.registers.ebx = angle;
    recomp_runtime.registers.esi = config;
    recomp_runtime.registers.ebp = first;

    (void)game_call_from(0x0004df6eu, entry - 0x24u, GAME_FN_COS_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &angle, 1u);
    value = game_x87_round(game_x87_st0() * (double)game_guest_read_f32(config + 0x10u));
    centre_x = x87_fstp(game_x87_round(value + (double)game_guest_read_f32(config + 4u)));
    game_guest_write_f32(entry - 0x0cu, centre_x);
    (void)game_call_from(0x0004df7eu, entry - 0x28u, GAME_FN_SIN_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &angle, 1u);
    value = game_x87_round(game_x87_st0() * (double)game_guest_read_f32(config + 0x10u));
    centre_z = x87_fstp(game_x87_round(value + (double)game_guest_read_f32(config + 8u)));
    game_guest_write_f32(entry - 8u, centre_z);
    limit = game_guest_read_u32(config + 0x0cu);
    recomp_runtime.registers.edi = limit;
    recomp_runtime.registers.ecx = base;
    recomp_runtime.registers.edx = second;

    value = game_x87_round((double)game_guest_read_f32(out + first * 4u) +
        (double)game_guest_read_f32(base + first * 4u));
    ex = x87_scratch(game_x87_round(value - (double)centre_x));
    game_guest_write_f32(entry + 8u, ex);
    value = game_x87_round((double)game_guest_read_f32(out + second * 4u) +
        (double)game_guest_read_f32(base + second * 4u));
    ez = x87_scratch(game_x87_round(value - (double)centre_z));
    game_guest_write_f32(entry + 4u, ez);
    {
        const uint32_t arguments[2] = { game_f32_to_bits(ez), game_f32_to_bits(ex) };

        recomp_runtime.registers.eax = arguments[1];
        diff = (game_call_from(0x0004dfc2u, entry - 0x2cu, GAME_FN_ATAN2_U16,
            arguments[0], recomp_runtime.registers.edx, arguments, 2u) - angle) &
            0xffffu;
    }
    if ((int32_t)diff > 0x8000) diff += 0xffff0000u;

    if ((int32_t)diff > (int32_t)limit) {
        twist = limit - diff;
    } else {
        recomp_runtime.registers.edx = 0u - limit;
        if ((int32_t)diff >= (int32_t)(0u - limit)) goto measure;
        twist = 0u - (limit + diff);
    }

    /* Rotate (ex, ez) back by the excess. */
    recomp_runtime.registers.eax = game_f32_to_bits(ex);
    recomp_runtime.registers.edi = twist;
    game_guest_write_u32(entry - 0x10u, 1u);
    game_guest_write_f32(entry - 4u, ex);
    (void)game_call_from(0x0004e002u, entry - 0x24u, GAME_FN_COS_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &twist, 1u);
    game_guest_write_f32(entry + 8u, x87_fstp(game_x87_round(
        game_x87_st0() * (double)game_guest_read_f32(entry + 8u))));
    (void)game_call_from(0x0004e010u, entry - 0x28u, GAME_FN_SIN_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &twist, 1u);
    value = game_x87_round(game_x87_st0() * (double)game_guest_read_f32(entry + 4u));
    game_guest_write_f32(entry + 8u, x87_fstp(game_x87_round(
        (double)game_guest_read_f32(entry + 8u) - value))); /* FSUBR */
    (void)game_call_from(0x0004e022u, entry - 0x2cu, GAME_FN_SIN_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &twist, 1u);
    game_guest_write_f32(entry - 4u, x87_fstp(game_x87_round(
        game_x87_st0() * (double)game_guest_read_f32(entry - 4u))));
    (void)game_call_from(0x0004e030u, entry - 0x30u, GAME_FN_COS_U16,
        recomp_runtime.registers.ecx, recomp_runtime.registers.edx, &twist, 1u);
    value = game_x87_round(game_x87_st0() * (double)game_guest_read_f32(entry + 4u));
    game_guest_write_f32(entry + 4u, x87_fstp(game_x87_round(
        value + (double)game_guest_read_f32(entry - 4u))));

measure:
    z = game_guest_read_f32(entry + 4u);
    x = game_guest_read_f32(entry + 8u);
    length = rope_fast_sqrt_inline(entry - 0x28u, 0x0004e068u, first, z * z + x * x);
    game_guest_write_f32(entry - 4u, length);
    span = game_guest_read_f32(config + 0x14u) - game_guest_read_f32(config + 0x10u);
    result = 0u;
    if (length > span) {
        const float scale = span / length;

        x = scale * x;
        z = scale * z;
    } else if (game_guest_read_u32(entry - 0x10u) == 0u) {
        goto finish;
    }
    recomp_runtime.registers.ecx = base;
    recomp_runtime.registers.edx = second;
    game_guest_write_f32(out + first * 4u,
        (x - game_guest_read_f32(base + first * 4u)) + game_guest_read_f32(entry - 0x0cu));
    game_guest_write_f32(out + second * 4u,
        (z - game_guest_read_f32(base + second * 4u)) + game_guest_read_f32(entry - 8u));
    result = out;
finish:
    recomp_runtime.registers.ebx = saved_ebx;
    recomp_runtime.registers.esi = saved_esi;
    recomp_runtime.registers.edi = saved_edi;
    recomp_runtime.registers.ebp = saved_ebp;
    kernel_return_caller_cleanup(result);
}

/* 0x59dd0: one rope node, EDI, with ESI = node+0x28 and EBX the rope.
   Velocity from last frame's position, damped by rope+0x74 and +0x78,
   gravity rope+0x70, wind (0x26bb80, scaled by rope+0x80); the node then
   moves by that velocity plus its share of the straight line between the
   anchors (frame+0x30, stepping by frame+0x20) and stays above the floor
   at frame+0x14. */
static void rope_integrate_node(uint32_t frame)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    float damp, drag, wind_scale, dx, dy, dz;

    r->edx = frame + 0x50u;
    game_guest_vec4_op(r->edx, r->edi, r->esi + 8u, true);
    damp = game_guest_read_f32(r->ebx + 0x74u);
    dy = game_guest_read_f32(frame + 0x54u) * damp;
    dz = game_guest_read_f32(frame + 0x58u) * damp;
    game_guest_write_f32(frame + 0x54u, dy);
    game_guest_write_f32(r->esi - 4u, dy + game_guest_read_f32(r->esi - 4u));
    game_guest_write_f32(frame + 0x58u, dz);
    game_guest_write_f32(r->esi, dz + game_guest_read_f32(r->esi));
    dx = damp * game_guest_read_f32(frame + 0x50u);
    game_guest_inc_f32(r->esi - 8u, dx);
    drag = game_guest_read_f32(r->ebx + 0x78u);
    game_guest_write_f32(r->esi - 8u, game_guest_read_f32(r->esi - 8u) * drag);
    game_guest_write_f32(r->esi, drag * game_guest_read_f32(r->esi));
    game_guest_push32(r->edi);
    game_guest_write_f32(r->esi - 4u, drag * game_guest_read_f32(r->esi - 4u));
    r->eax = r->esp + 0x44u;
    game_guest_push32(0u);
    game_guest_push32(r->eax);
    game_guest_write_f32(r->esp + 0x5cu, dx);
    game_guest_sub_f32(r->esi - 4u, r->esi - 4u, r->ebx + 0x70u);
    game_call_pushed(0x00059e75u, GAME_FN_WIND_SAMPLE);
    wind_scale = game_guest_read_f32(r->ebx + 0x80u);
    for (uint32_t lane = 0u; lane < 0x0cu; lane += 4u) {
        game_guest_write_f32(frame + 0x40u + lane,
            game_guest_read_f32(frame + 0x40u + lane) * wind_scale);
    }
    game_guest_add_f32(r->esi - 8u, r->esi - 8u, frame + 0x40u);
    game_guest_add_f32(r->esi - 4u, frame + 0x44u, r->esi - 4u);
    game_guest_add_f32(r->esi, frame + 0x48u, r->esi);
    r->ecx = r->edi;
    r->edx = game_guest_read_u32(r->ecx);
    r->eax = game_guest_read_u32(r->ecx + 4u);
    r->ecx = game_guest_read_u32(r->ecx + 8u);
    game_guest_write_u32(r->esi + 8u, r->edx);
    game_guest_write_u32(r->esi + 0x0cu, r->eax);
    game_guest_write_u32(r->esi + 0x10u, r->ecx);
    game_guest_add_f32(r->edi, r->esi - 8u, r->edi);
    game_guest_add_f32(r->esi - 0x24u, r->esi - 0x24u, r->esi - 4u);
    game_guest_add_f32(r->esi - 0x20u, r->esi - 0x20u, r->esi);
    game_guest_add_f32(r->edi, frame + 0x30u, r->edi);
    r->esp += 0x0cu;
    game_guest_add_f32(r->esi - 0x24u, r->esi - 0x24u, frame + 0x34u);
    game_guest_add_f32(r->esi - 0x20u, r->esi - 0x20u, frame + 0x38u);
    for (uint32_t lane = 0u; lane < 0x0cu; lane += 4u) {
        game_guest_sub_f32(frame + 0x30u + lane, frame + 0x30u + lane, frame + 0x20u + lane);
    }
    {
        const float floor_y = game_guest_read_f32(frame + 0x14u);

        if (floor_y > game_guest_read_f32(r->esi - 0x24u)) {
            game_guest_write_f32(r->esi - 0x24u, floor_y);
            game_guest_write_f32(r->esi, 0.0f);
            game_guest_write_f32(r->esi - 4u, 0.0f);
            game_guest_write_f32(r->esi - 8u, 0.0f);
        }
    }
}

/* 0x59cc0..0x5a217: the rope simulation body, skipped while the game's tasks
   are suspended. Frame slots (frame = ESP after the three pushes): +0x0c
   rest length, +0x10/+0x14 loop counters and the floor height, +0x14..+0x1c
   spilled offsets, +0x20 the per-node anchor step, +0x30 the running anchor
   offset, +0x40 the wind sample, +0x50 the velocity. */
static void rope_simulate(uint32_t frame)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    /* Both anchors: world position (vec4) at rope+0x28/+0x5c and rotated
       direction at frame+0x30/+0x20. */
    r->eax = r->ebx + 4u;
    game_guest_write_u32(frame + 0x10u, r->eax);
    r->esi = 0u;
    r->edi = r->eax + 0x14u;
    for (;;) {
        r->ecx = game_guest_read_u8(r->eax);
        r->ecx = game_bone_matrix_select(r->ecx, false, &r->eax);
        game_call_pushed(0x00059cfau, GAME_FN_MATRIX_LOAD);
        r->ecx = r->edi - 0x10u;
        r->edx = r->ecx + 0x20u;
        game_call_pushed(0x00059d05u, GAME_FN_MATRIX_TRANSFORM_POINT);
        r->ecx = r->edi;
        r->edx = r->esi != 0u ? frame + 0x20u : frame + 0x30u;
        game_call_pushed(0x00059d18u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO);
        r->edx = game_guest_read_u32(frame + 0x10u);
        ++r->esi;
        r->edx += 0x34u;
        r->edi += 0x34u;
        game_guest_write_u32(frame + 0x10u, r->edx);
        if ((int32_t)r->esi >= 2) break;
        r->eax = game_guest_read_u32(frame + 0x10u);
    }

    /* Floor under the first anchor, and the anchor step. */
    r->eax = game_guest_read_u32(r->ebx + 0x30u);
    r->ecx = game_guest_read_u32(r->ebx + 0x28u);
    r->edx = r->eax;
    game_guest_write_u32(frame + 0x14u, r->eax);
    game_guest_push32(r->edx);
    r->eax = r->ecx;
    game_guest_push32(r->eax);
    game_guest_push32(GAME_GUEST_STAGE_GROUND);
    game_guest_write_u32(r->esp + 0x1cu, r->ecx);
    game_call_pushed(0x00059d4au, GAME_FN_GROUND_HEIGHT);
    game_x87_set_st0(game_x87_round(game_x87_st0() + (double)ROPE_FLOOR_BIAS));
    r->edi = game_guest_read_u32(r->ebx + 0x9cu);
    r->ecx = r->esp + 0x2cu;
    {
        float x0;
        float x1;

        game_x87_fstp_f32(r->esp + 0x20u);
        r->edx = r->esp + 0x3cu;
        r->eax = r->ecx;
        game_guest_vec4_op(r->eax, r->edx, r->ecx, true);
        x0 = CLOTH_ONE;
        r->eax = game_guest_read_u8(r->ebx);
        r->ecx = r->eax - 1u;
        x1 = (float)(int32_t)r->ecx;
        x0 = x0 / x1;
        x1 = x0 * game_guest_read_f32(frame + 0x20u);
        game_guest_write_f32(frame + 0x20u, x1);
        x1 = game_guest_read_f32(frame + 0x24u) * x0;
        game_guest_write_f32(frame + 0x24u, x1);
        x1 = game_guest_read_f32(frame + 0x28u);
        r->esp += 0x0cu;
        x1 = x1 * x0;
        game_guest_write_f32(frame + 0x28u, x1);
    }
    if ((int32_t)r->eax > 0) {
        r->esi = r->edi + 0x28u;
        game_guest_write_u32(frame + 0x10u, r->eax);
        do {
            rope_integrate_node(frame);
            r->eax = game_guest_read_u32(frame + 0x10u);
            r->edi += 0x40u;
            r->esi += 0x40u;
            --r->eax;
            game_guest_write_u32(frame + 0x10u, r->eax);
        } while (r->eax != 0u);
    }

    /* Rest length from the first anchor down the rope... */
    r->ecx = game_guest_read_u8(r->ebx);
    r->esi = game_guest_read_u32(r->ebx + 0x9cu);
    r->eax = r->ebx + 0x28u;
    if ((int32_t)r->ecx > 0) {
        r->edi = r->ecx;
        do {
            const float dz = game_guest_read_f32(r->esi + 8u) - game_guest_read_f32(r->eax + 8u);
            const float dy = game_guest_read_f32(r->esi + 4u) - game_guest_read_f32(r->eax + 4u);
            const float dx = game_guest_read_f32(r->esi) - game_guest_read_f32(r->eax);

            game_guest_write_f32(frame + 0x1cu, dz);
            game_guest_write_f32(frame + 0x18u, dy);
            game_guest_write_f32(frame + 0x14u, dx);
            if (game_cloth_sqrt_exceeds(0x0005a026u, (dz * dz + dy * dy) + dx * dx,
                    frame + 0x10u, frame + 0x0cu)) {
                game_cloth_pull_point(r->esi, game_cloth_pull_scale(frame + 0x10u, frame + 0x0cu),
                    frame + 0x14u, frame + 0x18u, frame + 0x1cu);
            }
            r->eax = r->esi;
            r->esi += 0x40u;
            --r->edi;
        } while (r->edi != 0u);
    }

    /* ...then from the second anchor back up. */
    r->ecx = game_guest_read_u8(r->ebx);
    r->esi = game_guest_read_u32(r->ebx + 0x9cu);
    r->edx = r->ecx << 6;
    r->eax = r->ebx + 0x5cu;
    r->esi = r->edx + r->esi - 0x40u;
    if ((int32_t)r->ecx > 0) {
        r->edi = r->ecx;
        do {
            const float dz = game_guest_read_f32(r->esi + 8u) - game_guest_read_f32(r->eax + 8u);
            const float dy = game_guest_read_f32(r->esi + 4u) - game_guest_read_f32(r->eax + 4u);
            const float dx = game_guest_read_f32(r->esi) - game_guest_read_f32(r->eax);

            game_guest_write_f32(frame + 0x14u, dz);
            game_guest_write_f32(frame + 0x18u, dy);
            game_guest_write_f32(frame + 0x1cu, dx);
            if (game_cloth_sqrt_exceeds(0x0005a126u, (dz * dz + dy * dy) + dx * dx,
                    frame + 0x10u, frame + 0x0cu)) {
                game_cloth_pull_point(r->esi, game_cloth_pull_scale(frame + 0x10u, frame + 0x0cu),
                    frame + 0x1cu, frame + 0x18u, frame + 0x14u);
            }
            r->eax = r->esi;
            r->esi -= 0x40u;
            --r->edi;
        } while (r->edi != 0u);
    }

    /* Each segment (node - previous, into node+0x10) goes through the
       constraint chain at rope+0x88, then the node is rebuilt from it. */
    r->ecx = game_guest_read_u8(r->ebx);
    r->esi = game_guest_read_u32(r->ebx + 0x9cu);
    r->edi = r->ebx + 0x28u;
    if ((int32_t)r->ecx > 0) {
        r->eax = r->esi + 0x10u;
        game_guest_write_u32(frame + 0x10u, r->eax);
        game_guest_write_u32(frame + 0x14u, r->ecx);
        for (;;) {
            float from[4];
            float segment[4];

            game_guest_read_vec4(r->edi, from);
            game_guest_read_vec4(r->esi, segment);
            game_guest_push32(r->eax);
            for (unsigned lane = 0u; lane < 4u; ++lane) {
                segment[lane] = segment[lane] - from[lane];
            }
            game_guest_write_vec4(r->eax, segment);
            r->eax = game_guest_read_u32(r->esp + 0x10u);
            r->ecx = game_guest_read_u32(r->ebx + 0x88u);
            game_guest_push32(r->edi);
            game_guest_push32(r->eax);
            game_guest_push32(r->ecx);
            game_call_pushed(0x0005a1efu, GAME_FN_POSE_CONSTRAINTS);
            r->eax = game_guest_read_u32(r->esp + 0x20u);
            game_guest_read_vec4(r->eax, segment);
            game_guest_read_vec4(r->edi, from);
            r->eax += 0x40u;
            game_guest_write_u32(r->esp + 0x20u, r->eax);
            r->eax = game_guest_read_u32(r->esp + 0x24u);
            for (unsigned lane = 0u; lane < 4u; ++lane) {
                from[lane] = from[lane] + segment[lane];
            }
            game_guest_write_vec4(r->esi, from);
            r->edi = r->esi;
            r->esp += 0x10u;
            r->esi += 0x40u;
            --r->eax;
            game_guest_write_u32(r->esp + 0x14u, r->eax);
            if (r->eax == 0u) break;
            r->eax = game_guest_read_u32(r->esp + 0x10u);
        }
    }
}

/* 0x00059c90: cdecl (rope *), ret 0. A rope with node count +0 of 0 does
   nothing. Unless the game's tasks are suspended, it publishes both anchors
   (bone byte, local point, direction at +0x04/+0x08/+0x18 and +0x38/+0x3c/
   +0x4c), integrates the 0x40-byte nodes at +0x9c, pulls them to the rest
   length +0x6c from each end and runs them through the constraint chain.
   It then skins the rope through 0x57010 when the id list at +0x8c starts
   with -1 or -2. */
static void fighter_rope_update(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    uint32_t frame;
    bool empty;

    game_guest_push32(r->ebp);
    r->ebp = r->esp;
    r->esp = (r->esp & 0xfffffff0u) - 0x54u;
    game_guest_push32(r->ebx);
    r->ebx = game_guest_read_u32(r->ebp + 8u);
    empty = game_guest_read_u8(r->ebx) == 0u;
    game_guest_push32(r->esi);
    game_guest_push32(r->edi);
    frame = r->esp;
    if (!empty) {
        r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
        game_guest_write_u32(frame + 0x0cu, game_guest_read_u32(r->ebx + 0x6cu));
        if ((uint8_t)r->eax == 0u) rope_simulate(frame);

        r->eax = game_guest_read_u32(r->ebx + 0x8cu);
        if (r->eax != 0u) {
            uint16_t id;

            r->eax = (r->eax & 0xffff0000u) | game_guest_read_u16(r->eax);
            id = (uint16_t)r->eax;
            if (id == 0xffffu || id == 0xfffeu) {
                game_guest_push32(r->ebx);
                game_call_pushed(0x0005a238u, GAME_FN_ROPE_SKIN);
                r->esp += 4u;
            }
        }
    }
    r->edi = game_guest_pop32();
    r->esi = game_guest_pop32();
    r->ebx = game_guest_pop32();
    r->esp = r->ebp;
    r->ebp = game_guest_pop32();
    kernel_return_caller_cleanup(r->eax);
}

RecompFunction recomp_fighter_rope_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0004bb60u: return cloth_point_distance_pull;
    case 0x0004bde0u: return fighter_segment_keep_above_floor;
    case 0x0004df20u: return cloth_twist_limit;
    case 0x0004ed80u: return cloth_grid_distance_pass;
    case 0x00059c90u: return fighter_rope_update;
    default: return NULL;
    }
}
