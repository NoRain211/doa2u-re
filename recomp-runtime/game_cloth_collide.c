/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled cloth collision shared by the strand, grid and rope
   simulations, 0x4ce80-0x4fc3a.

   0x4ce80 (cloth_segment_collide) moves a strand's chain into each collision
   shape's bone space (a 0x1c0-byte stack scratch of vec4s), calls the shape's
   handler from g_pose_segment_constraint_handlers (0x64c7c0) for every
   segment pair, and moves the points back. The four handlers bound here push
   a segment out of an axis-aligned capsule (0x4d290), a sphere (0x4d4e0), an
   ellipsoid (0x4d6d0) and a z-axis tapered capsule (0x4d920); each is cdecl
   (a, b, shape) -> 1 when moved, a and b bone-space vec4s that may alias.
   0x4f9a0 and 0x4fb80 run a cloth grid record's shapes over its grid edges
   and over single nodes.

   Rollback SyncTest hashes guest RAM and later code reads leftover stack, so
   these bodies transliterate the original on recomp_runtime.registers: the
   frame, spill slots, each callee's ESP and return address match, and the
   callee-saved registers are popped back from their prologue slots. XMM
   registers are not written back: no caller or callee reads one across a
   call. */
#include "game_decomp_abi.h"

/* A node weight of 900.0 pins it. */
#define CLOTH_PIN_FROZEN 900.0f

/* Zero-length segment checks with the original's UCOMISS/LAHF on r->eax. */
static bool segment_is_zero2(float a, float b)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    r->eax = game_set_ah(r->eax, game_ucomiss_ah(a, 0.0f));
    if (a != 0.0f) return false;
    r->eax = game_set_ah(r->eax, game_ucomiss_ah(b, 0.0f));
    return b == 0.0f;
}

static bool segment_is_zero3(float a, float b, float c)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    if (!segment_is_zero2(a, b)) return false;
    r->eax = game_set_ah(r->eax, game_ucomiss_ah(c, 0.0f));
    return c == 0.0f;
}

/* Closest-point parameter t = clamp(-num / den, 0.0f, 1.0f), keeping the
   original's compare order (NaN stays NaN). */
static float segment_clamp_t(float num, float den)
{
    const float t = 0.0f - (num / den);

    if (0.0f > t) return 0.0f;
    {
        const float one = game_guest_read_f32(GAME_GUEST_F32_ONE_ADDR);

        return t > one ? one : t;
    }
}

/* Shared sqrt + spill + x87 compare + push-out scale tail of 0x4d290, 0x4d4e0,
   0x4d6d0 and 0x4d920. */
static bool segment_sqrt_push_scale(uint32_t call_esp, uint32_t return_address,
    float dist_sq, uint32_t dist_slot, uint32_t radius_addr,
    uint32_t reload_ecx_slot, float *scale_out)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    float dist, zero, scale;

    game_call_arg1(call_esp, return_address, GAME_FN_FAST_SQRT, game_f32_to_bits(dist_sq));
    game_guest_write_f32(dist_slot, (float)game_x87_st0());
    if (reload_ecx_slot != 0u) r->ecx = game_guest_read_u32(reload_ecx_slot);
    game_x87_push((double)game_guest_read_f32(radius_addr));
    if (!game_x87_fcomip_pop2()) return false;
    dist = game_guest_read_f32(dist_slot);
    zero = game_guest_read_f32(GAME_GUEST_F32_ZERO_ADDR);
    scale = game_guest_read_f32(GAME_GUEST_F32_ONE_ADDR);
    r->eax = game_set_ah(r->eax, game_ucomiss_ah(dist, zero));
    if (!(dist == zero)) scale = (game_guest_read_f32(radius_addr) - dist) / dist;
    *scale_out = scale;
    return true;
}

/* 0x0004d290: capsule along axis (int)shape[0] (0 x, 1 y, else z), centre
   shape[1..2] in the other two axes, radius shape[3], axis span shape[4]
   to shape[5]. Frame: SUB ESP,0xc then EBX, EBP, ESI, EDI. */
static void cloth_segment_collide_capsule(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    uint32_t result = 0u;
    float du, dv, ou, ov, t, cu, cv, cz, scale;

    r->ecx = game_guest_read_u32(entry + 0x0cu);
    r->eax = (uint32_t)game_cvttss2si(game_guest_read_f32(r->ecx));
    game_guest_write_u32(entry - 0x10u, r->ebx);
    game_guest_write_u32(entry - 0x14u, r->ebp);
    game_guest_write_u32(entry - 0x18u, r->esi);
    game_guest_write_u32(entry - 0x1cu, r->edi);
    if (r->eax == 0u) {
        r->edx = 0u;
        r->edi = 2u;
        r->ebx = 1u;
    } else {
        r->edi = 0u;
        r->eax -= 1u;
        r->edx = r->eax == 0u ? 1u : 2u;
        r->ebx = r->eax == 0u ? 2u : 1u;
    }
    game_guest_write_u32(entry - 0x0cu, r->edx);
    r->esi = game_guest_read_u32(entry + 4u);
    r->ebp = game_guest_read_u32(entry + 8u);
    du = game_guest_read_f32(r->ebp + r->edi * 4u) - game_guest_read_f32(r->esi + r->edi * 4u);
    ou = game_guest_read_f32(r->esi + r->edi * 4u) - game_guest_read_f32(r->ecx + 4u);
    ov = game_guest_read_f32(r->esi + r->ebx * 4u) - game_guest_read_f32(r->ecx + 8u);
    dv = game_guest_read_f32(r->ebp + r->ebx * 4u) - game_guest_read_f32(r->esi + r->ebx * 4u);
    if (segment_is_zero2(du, dv)) goto done;
    /* Closest point of the segment to the axis, t clamped to [0, 1]. */
    t = segment_clamp_t((dv * ov) + (du * ou), (dv * dv) + (du * du));
    cu = (t * du) + ou;
    cz = ((game_guest_read_f32(r->ebp + r->edx * 4u) -
        game_guest_read_f32(r->esi + r->edx * 4u)) * t) +
        game_guest_read_f32(r->esi + r->edx * 4u);
    cv = (t * dv) + ov;
    game_guest_write_f32(entry - 8u, cu);
    game_guest_write_f32(entry - 4u, cv);
    if (cz > game_guest_read_f32(r->ecx + 0x14u)) {
        game_guest_write_f32(entry + 4u, cz - game_guest_read_f32(r->ecx + 0x14u));
    } else {
        const float lo = game_guest_read_f32(r->ecx + 0x10u);

        game_guest_write_f32(entry + 4u, lo > cz ? cz - lo : 0.0f);
    }
    cz = game_guest_read_f32(entry + 4u);
    if (!segment_sqrt_push_scale(entry - 0x1cu, 0x0004d404u,
            ((cz * cz) + (cv * cv)) + (cu * cu), entry + 8u, r->ecx + 0x0cu,
            entry + 0x0cu, &scale)) {
        goto done;
    }
    {
        const float pu = game_guest_read_f32(entry - 8u) * scale;
        const float pz = game_guest_read_f32(entry + 4u) * scale;
        const float pv = game_guest_read_f32(entry - 4u) * scale;

        r->eax = game_guest_read_u32(entry - 0x0cu);
        game_guest_write_f32(r->esi + r->edi * 4u, pu + game_guest_read_f32(r->esi + r->edi * 4u));
        game_guest_write_f32(r->esi + r->eax * 4u, pz + game_guest_read_f32(r->esi + r->eax * 4u));
        game_guest_inc_f32(r->esi + r->ebx * 4u, pv);
        game_guest_inc_f32(r->ebp + r->edi * 4u, pu);
        game_guest_inc_f32(r->ebp + r->eax * 4u, pz);
        game_guest_inc_f32(r->ebp + r->ebx * 4u, pv);
        result = 1u;
    }
done:
    r->eax = result;
    r->edi = game_guest_read_u32(entry - 0x1cu);
    r->esi = game_guest_read_u32(entry - 0x18u);
    r->ebp = game_guest_read_u32(entry - 0x14u);
    r->ebx = game_guest_read_u32(entry - 0x10u);
    r->esp = entry + 4u;
}

/* 0x0004d4e0: sphere centre shape[0..2], radius shape[3]. Frame: PUSH ECX,
   EBX, EBP, ESI, EDI; the slot of the pushed ECX is reused and popped
   back into ECX on return. */
static void cloth_segment_collide_sphere(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    float ox, oy, oz, dx, dy, dz, t, cx, cy, cz, scale;

    game_guest_write_u32(entry - 4u, r->ecx);
    game_guest_write_u32(entry - 8u, r->ebx);
    r->ebx = game_guest_read_u32(entry + 0x0cu);
    game_guest_write_u32(entry - 0x0cu, r->ebp);
    game_guest_write_u32(entry - 0x10u, r->esi);
    r->esi = game_guest_read_u32(entry + 4u);
    oz = game_guest_read_f32(r->esi + 8u) - game_guest_read_f32(r->ebx + 8u);
    ox = game_guest_read_f32(r->esi) - game_guest_read_f32(r->ebx);
    oy = game_guest_read_f32(r->esi + 4u) - game_guest_read_f32(r->ebx + 4u);
    game_guest_write_u32(entry - 0x14u, r->edi);
    r->edi = game_guest_read_u32(entry + 8u);
    dx = game_guest_read_f32(r->edi) - game_guest_read_f32(r->esi);
    dy = game_guest_read_f32(r->edi + 4u) - game_guest_read_f32(r->esi + 4u);
    dz = game_guest_read_f32(r->edi + 8u) - game_guest_read_f32(r->esi + 8u);
    r->ebp = 0u;
    game_guest_write_f32(entry + 4u, oz);
    if (segment_is_zero3(dx, dy, dz)) goto done;
    t = segment_clamp_t(((dz * oz) + (dy * oy)) + (dx * ox),
        ((dz * dz) + (dy * dy)) + (dx * dx));
    cz = (t * dz) + game_guest_read_f32(entry + 4u);
    cy = (t * dy) + oy;
    cx = (t * dx) + ox;
    game_guest_write_f32(entry - 4u, cz);
    game_guest_write_f32(entry + 0x0cu, cx);
    game_guest_write_f32(entry + 8u, cy);
    if (!segment_sqrt_push_scale(entry - 0x14u, 0x0004d60au,
            ((cz * cz) + (cy * cy)) + (cx * cx), entry + 4u, r->ebx + 0x0cu,
            0u, &scale)) {
        goto done;
    }
    {
        const float px = game_guest_read_f32(entry + 0x0cu) * scale;
        const float py = game_guest_read_f32(entry + 8u) * scale;
        const float pz = game_guest_read_f32(entry - 4u) * scale;

        game_guest_inc_f32(r->esi, px);
        game_guest_write_f32(r->edi, px + game_guest_read_f32(r->edi));
        game_guest_write_f32(r->esi + 4u, py + game_guest_read_f32(r->esi + 4u));
        game_guest_inc_f32(r->edi + 4u, py);
        game_guest_inc_f32(r->esi + 8u, pz);
        game_guest_inc_f32(r->edi + 8u, pz);
        r->ebp = 1u;
    }
done:
    r->eax = r->ebp;
    r->edi = game_guest_read_u32(entry - 0x14u);
    r->esi = game_guest_read_u32(entry - 0x10u);
    r->ebp = game_guest_read_u32(entry - 0x0cu);
    r->ebx = game_guest_read_u32(entry - 8u);
    r->ecx = game_guest_read_u32(entry - 4u);
    r->esp = entry + 4u;
}

/* 0x0004d6d0: ellipsoid centre shape[0..2], radii shape[3..5]; the segment
   is tested against the unit sphere in the scaled space. Frame: SUB ESP,
   0x10 then EBX, ESI, EDI. */
static void cloth_segment_collide_ellipsoid(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    uint32_t result = 0u;
    float one, rx, ry, rz, inv_x, inv_y, inv_z;
    float ox, oy, oz, dx, dy, dz, t, cx, cy, cz, scale;

    r->eax = game_guest_read_u32(entry + 0x0cu);
    rx = game_guest_read_f32(r->eax + 0x0cu);
    one = game_guest_read_f32(GAME_GUEST_F32_ONE_ADDR);
    ry = game_guest_read_f32(r->eax + 0x10u);
    rz = game_guest_read_f32(r->eax + 0x14u);
    game_guest_write_u32(entry - 0x14u, r->ebx);
    game_guest_write_u32(entry - 0x18u, r->esi);
    r->esi = game_guest_read_u32(entry + 4u);
    inv_x = one / rx;
    inv_y = one / ry;
    inv_z = one / rz;
    game_guest_write_u32(entry - 0x1cu, r->edi);
    r->edi = game_guest_read_u32(entry + 8u);
    game_guest_write_f32(entry - 0x10u, rx);
    game_guest_write_f32(entry - 0x0cu, ry);
    game_guest_write_f32(entry - 4u, rz);
    ox = (game_guest_read_f32(r->esi) - game_guest_read_f32(r->eax)) * inv_x;
    oy = (game_guest_read_f32(r->esi + 4u) - game_guest_read_f32(r->eax + 4u)) * inv_y;
    oz = (game_guest_read_f32(r->esi + 8u) - game_guest_read_f32(r->eax + 8u)) * inv_z;
    dx = (game_guest_read_f32(r->edi) - game_guest_read_f32(r->esi)) * inv_x;
    dy = (game_guest_read_f32(r->edi + 4u) - game_guest_read_f32(r->esi + 4u)) * inv_y;
    dz = (game_guest_read_f32(r->edi + 8u) - game_guest_read_f32(r->esi + 8u)) * inv_z;
    r->ebx = 0u;
    game_guest_write_f32(entry + 0x0cu, oz);
    if (segment_is_zero3(dx, dy, dz)) goto done;
    t = segment_clamp_t(((dz * oz) + (dy * oy)) + (dx * ox),
        ((dz * dz) + (dy * dy)) + (dx * dx));
    cx = (t * dx) + ox;
    cy = (t * dy) + oy;
    cz = (t * dz) + game_guest_read_f32(entry + 0x0cu);
    game_guest_write_f32(entry + 8u, cy);
    game_guest_write_f32(entry + 4u, cx);
    game_guest_write_f32(entry - 8u, cz);
    if (!segment_sqrt_push_scale(entry - 0x1cu, 0x0004d84eu,
            ((cz * cz) + (cy * cy)) + (cx * cx), entry + 0x0cu,
            GAME_GUEST_F32_ONE_ADDR, 0u, &scale)) {
        goto done;
    }
    {
        const float px = (game_guest_read_f32(entry + 4u) * scale) *
            game_guest_read_f32(entry - 0x10u);
        const float py = (game_guest_read_f32(entry + 8u) * scale) *
            game_guest_read_f32(entry - 0x0cu);
        const float pz = (game_guest_read_f32(entry - 8u) * scale) *
            game_guest_read_f32(entry - 4u);

        game_guest_inc_f32(r->esi, px);
        game_guest_write_f32(r->edi, px + game_guest_read_f32(r->edi));
        game_guest_inc_f32(r->esi + 4u, py);
        game_guest_write_f32(r->edi + 4u, py + game_guest_read_f32(r->edi + 4u));
        game_guest_inc_f32(r->esi + 8u, pz);
        game_guest_write_f32(r->edi + 8u, pz + game_guest_read_f32(r->edi + 8u));
        result = 1u;
    }
done:
    r->eax = result;
    r->edi = game_guest_read_u32(entry - 0x1cu);
    r->esi = game_guest_read_u32(entry - 0x18u);
    r->ebx = game_guest_read_u32(entry - 0x14u);
    r->esp = entry + 4u;
}

/* 0x0004d920: capsule along z whose radius runs from shape[2] at z =
   shape[4] to shape[3] at z = shape[5], centre shape[0..1]. Frame: SUB
   ESP,8 then EBX, ESI, EDI. */
static void cloth_segment_collide_tapered_capsule(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    uint32_t result = 0u;
    float ox, oy, dx, dy, t, cx, cy, cz, scale;

    r->ecx = game_guest_read_u32(entry + 0x0cu);
    game_guest_write_u32(entry - 0x0cu, r->ebx);
    game_guest_write_u32(entry - 0x10u, r->esi);
    r->esi = game_guest_read_u32(entry + 4u);
    ox = game_guest_read_f32(r->esi) - game_guest_read_f32(r->ecx);
    oy = game_guest_read_f32(r->esi + 4u) - game_guest_read_f32(r->ecx + 4u);
    game_guest_write_u32(entry - 0x14u, r->edi);
    r->edi = game_guest_read_u32(entry + 8u);
    dx = game_guest_read_f32(r->edi) - game_guest_read_f32(r->esi);
    dy = game_guest_read_f32(r->edi + 4u) - game_guest_read_f32(r->esi + 4u);
    r->ebx = 0u;
    if (segment_is_zero2(dx, dy)) goto done;
    t = segment_clamp_t((dy * oy) + (dx * ox), (dy * dy) + (dx * dx));
    cx = (t * dx) + ox;
    cz = ((game_guest_read_f32(r->edi + 8u) - game_guest_read_f32(r->esi + 8u)) * t) +
        game_guest_read_f32(r->esi + 8u);
    cy = (t * dy) + oy;
    game_guest_write_f32(entry - 8u, cx);
    game_guest_write_f32(entry - 4u, cy);
    if (cz > game_guest_read_f32(r->ecx + 0x14u)) {
        game_guest_write_f32(entry + 4u, game_guest_read_f32(r->ecx + 0x0cu));
        game_guest_write_f32(entry + 0x0cu, cz - game_guest_read_f32(r->ecx + 0x14u));
    } else {
        const float lo = game_guest_read_f32(r->ecx + 0x10u);
        const float dz = cz - lo;

        if (lo > cz) {
            game_guest_write_f32(entry + 4u, game_guest_read_f32(r->ecx + 8u));
            game_guest_write_f32(entry + 0x0cu, dz);
        } else {
            const float u = dz / (game_guest_read_f32(r->ecx + 0x14u) - lo);
            const float rad = (u * (game_guest_read_f32(r->ecx + 0x0cu) -
                game_guest_read_f32(r->ecx + 8u))) + game_guest_read_f32(r->ecx + 8u);

            game_guest_write_f32(entry + 4u, rad);
            game_guest_write_f32(entry + 0x0cu, 0.0f);
        }
    }
    cz = game_guest_read_f32(entry + 0x0cu);
    if (!segment_sqrt_push_scale(entry - 0x14u, 0x0004da89u,
            ((cz * cz) + (cy * cy)) + (cx * cx), entry + 8u, entry + 4u,
            0u, &scale)) {
        goto done;
    }
    {
        const float px = game_guest_read_f32(entry - 8u) * scale;
        const float pz = game_guest_read_f32(entry + 0x0cu) * scale;
        const float py = game_guest_read_f32(entry - 4u) * scale;

        game_guest_inc_f32(r->esi, px);
        game_guest_inc_f32(r->esi + 8u, pz);
        game_guest_write_f32(r->esi + 4u, py + game_guest_read_f32(r->esi + 4u));
        game_guest_write_f32(r->edi, px + game_guest_read_f32(r->edi));
        game_guest_write_f32(r->edi + 8u, pz + game_guest_read_f32(r->edi + 8u));
        game_guest_write_f32(r->edi + 4u, py + game_guest_read_f32(r->edi + 4u));
        result = 1u;
    }
done:
    r->eax = result;
    r->edi = game_guest_read_u32(entry - 0x14u);
    r->esi = game_guest_read_u32(entry - 0x10u);
    r->ebx = game_guest_read_u32(entry - 0x0cu);
    r->esp = entry + 4u;
}

/* The 4-wide unrolled loops: offsets in floats from each group, and whether
   the destination is the first ADDSS operand. */
static const uint8_t k_group_lanes[12] = { 0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14 };
static const uint8_t k_group_dst_first[12] = { 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };

/* points[i].xyz += offsets[i].xyz (sign 1) or -= (sign -1), over count
   vec4s, as the original's 4-wide and remainder loops. Returns the
   remainder and leaves the registers as the loops do. */
static void offset_points(uint32_t sp, uint32_t offsets, uint32_t points,
    uint32_t count, bool add)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    r->esi = offsets;
    r->edx = points;
    r->ebx = count;
    if ((int32_t)count >= 4) {
        uint32_t groups;

        r->edi = offsets - points;
        game_guest_write_u32(sp + 0x14u, r->edi);
        groups = ((count - 4u) >> 2) + 1u;
        r->ecx = offsets + 0x24u;
        r->eax = points + 0x14u;
        r->ebx = count - groups * 4u;
        r->ebp = game_guest_read_u32(sp + 0x14u);
        for (r->edi = groups; r->edi != 0u; --r->edi) {
            for (unsigned i = 0u; i < 12u; ++i) {
                const uint32_t d = r->edx + k_group_lanes[i] * 4u;
                const uint32_t s = r->esi + k_group_lanes[i] * 4u;

                if (!add) game_guest_sub_f32(d, d, s);
                else if (k_group_dst_first[i] != 0u) game_guest_add_f32(d, d, s);
                else game_guest_add_f32(d, s, d);
            }
            r->esi += 0x40u;
            r->ecx += 0x40u;
            r->edx += 0x40u;
            r->eax += 0x40u;
        }
    }
    for (; (int32_t)r->ebx > 0; --r->ebx) {
        if (add) {
            game_guest_add_f32(r->edx, r->edx, r->esi);
            game_guest_add_f32(r->edx + 4u, r->esi + 4u, r->edx + 4u);
            game_guest_add_f32(r->edx + 8u, r->esi + 8u, r->edx + 8u);
        } else {
            game_guest_sub_f32(r->edx, r->edx, r->esi);
            game_guest_sub_f32(r->edx + 4u, r->edx + 4u, r->esi + 4u);
            game_guest_sub_f32(r->edx + 8u, r->edx + 8u, r->esi + 8u);
        }
        r->esi += 0x10u;
        r->edx += 0x10u;
    }
}

/* Transforms count points between the caller's array and the scratch at
   sp+0x20, through 0x2842c0 (ECX = in, EDX = out). */
static void transform_points(uint32_t sp, uint32_t entry, uint32_t points,
    bool to_scratch, uint32_t return_address)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    r->eax = game_guest_read_u8(game_guest_read_u32(entry + 4u) + 5u);
    r->esi = points;
    if ((int32_t)r->eax <= 0) return;
    r->edi = (sp + 0x20u) - points;
    for (r->ebx = r->eax; r->ebx != 0u; --r->ebx) {
        if (to_scratch) {
            r->edx = r->edi + r->esi;
            r->ecx = r->esi;
        } else {
            r->ecx = r->edi + r->esi;
            r->edx = r->esi;
        }
        game_call_at(sp, return_address, GAME_FN_MATRIX_TRANSFORM_POINT, NULL, 0u);
        r->esi += 0x10u;
    }
    r->edi = game_guest_read_u32(entry + 4u);
}

/* 0x0004ce80: cdecl (strand, offsets, points). */
static void cloth_segment_collide(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    const uint32_t sp = entry - 0x1e0u;
    uint32_t offsets;
    uint32_t points;

    game_guest_write_u32(entry - 0x1d4u, r->edi);
    r->edi = game_guest_read_u32(entry + 4u);
    r->eax = game_guest_read_u32(r->edi + 0x58u);
    game_guest_write_u32(sp + 0x10u, r->eax);
    if (r->eax == 0u) {
        r->edi = game_guest_read_u32(entry - 0x1d4u);
        r->esp = entry + 4u;
        return;
    }
    offsets = game_guest_read_u32(entry + 8u);
    points = game_guest_read_u32(entry + 0x0cu);
    game_guest_write_u32(entry - 0x1d8u, r->ebx);
    game_guest_write_u32(entry - 0x1dcu, r->ebp);
    game_guest_write_u32(entry - 0x1e0u, r->esi);
    offset_points(sp, offsets, points, game_guest_read_u8(r->edi + 5u), true);
    r->ebp = points;
    r->edi = game_guest_read_u32(entry + 4u);
    r->eax = game_guest_read_u32(sp + 0x10u);
    r->ecx = offsets;

    /* Segment pairs: a closed chain (byte +0 clear) pairs the last point
       with the first, an open one starts at the first pair. */
    r->edx = game_guest_read_u8(r->edi + 5u);
    if (game_guest_read_u8(r->edi) == 0u) {
        game_guest_write_u32(sp + 0x14u, r->edx);
        r->edx = sp + (r->edx << 4) + 0x10u;
        game_guest_write_u32(sp + 0x18u, r->edx);
        r->edx = sp + 0x20u;
    } else {
        r->edx -= 1u;
        game_guest_write_u32(sp + 0x14u, r->edx);
        r->edx = sp + 0x20u;
        game_guest_write_u32(sp + 0x18u, r->edx);
        r->edx = sp + 0x30u;
    }
    game_guest_write_u32(sp + 0x1cu, r->edx);

    while (game_guest_read_u8(r->eax + 1u) != 0xffu) {
        r->ecx = game_bone_matrix_select(game_guest_read_u8(r->eax),
            true, &r->eax);
        game_call_at(sp, 0x0004d068u, GAME_FN_MATRIX_LOAD, NULL, 0u);
        transform_points(sp, entry, r->ebp, true, 0x0004d08au);

        r->ecx = game_guest_read_u32(sp + 0x14u);
        r->eax = game_guest_read_u32(sp + 0x18u);
        r->esi = game_guest_read_u32(sp + 0x1cu);
        if ((int32_t)r->ecx > 0) {
            r->ebx = game_guest_read_u32(sp + 0x10u) + 4u;
            for (r->edi = r->ecx; r->edi != 0u; --r->edi) {
                const uint32_t arguments[3] = { r->eax, r->esi, r->ebx };

                r->ecx = game_guest_read_u32(sp + 0x10u);
                r->edx = game_guest_read_u8(r->ecx + 1u);
                game_call_at(sp, 0x0004d0c2u, game_guest_read_u32(
                    GAME_GUEST_SEGMENT_SHAPE_HANDLERS + r->edx * 4u), arguments, 3u);
                r->eax = r->esi;
                r->esi += 0x10u;
            }
            r->edi = game_guest_read_u32(entry + 4u);
        }

        r->eax = game_guest_read_u32(sp + 0x10u);
        r->ecx = game_bone_matrix_select(game_guest_read_u8(r->eax),
            false, &r->eax);
        game_call_at(sp, 0x0004d100u, GAME_FN_MATRIX_LOAD, NULL, 0u);
        transform_points(sp, entry, r->ebp, false, 0x0004d11cu);

        r->eax = game_guest_read_u32(sp + 0x10u);
        r->ecx = game_set_low8(r->ecx, game_guest_read_u8(r->eax + 0x1du));
        r->eax += 0x1cu;
        game_guest_write_u32(sp + 0x10u, r->eax);
        if ((r->ecx & 0xffu) == 0xffu) {
            r->ecx = offsets;
            break;
        }
    }

    offset_points(sp, offsets, points, game_guest_read_u8(r->edi + 5u), false);
    r->esi = game_guest_read_u32(sp);
    r->ebp = game_guest_read_u32(entry - 0x1dcu);
    r->ebx = game_guest_read_u32(entry - 0x1d8u);
    r->edi = game_guest_read_u32(entry - 0x1d4u);
    r->esp = entry + 4u;
}

/* EAX = rows * columns; ECX = node; CALL 0x284260 for each node, then EBP
   reloads the shape cursor at [ESP+0x10]. EBX is the record. */
static void collide_transform_nodes(uint32_t return_address)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    r->eax = game_guest_read_u8(r->ebx + 6u);
    r->ecx = game_guest_read_u8(r->ebx + 5u);
    r->esi = game_guest_read_u32(r->ebx + 0x70u);
    r->eax *= r->ecx;
    if ((int32_t)r->eax <= 0) return;
    r->ebp = r->eax;
    do {
        r->ecx = r->esi;
        game_call_pushed(return_address, GAME_FN_MATRIX_TRANSFORM_IN_PLACE);
        r->esi += 0x40u;
        --r->ebp;
    } while (r->ebp != 0u);
    r->ebp = game_guest_read_u32(r->esp + 0x10u);
}

/* 0x0004f9a0: cdecl (record *), ret 0. Runs the record's shape list
   (record+0x58, 0x1c-byte entries {u8 bone, u8 kind, ..., params at +4},
   bone 0xff... ends at kind 0xff) over every edge between adjacent grid
   columns (column pointers at record+0x48 + i*0x1c + 0x14), the closing
   edge (last, first) too when record+0 is 0. Each run of entries on one bone
   moves the whole grid into that bone's space with the inverse palette,
   calls g_pose_segment_constraint_handlers[kind](a, b, params) for each
   pair of unpinned nodes, then moves the grid back. The bone cache lands in
   the low byte of the record argument slot. */
static void fighter_cloth_grid_collide(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    bool closed;

    r->esp -= 0x18u;
    game_guest_push32(r->ebx);
    r->ebx = game_guest_read_u32(r->esp + 0x20u);
    game_guest_push32(r->ebp);
    r->ebp = game_guest_read_u32(r->ebx + 0x58u);
    r->ecx = 0u;
    game_guest_write_u32(r->esp + 8u, r->ebp);
    if (r->ebp != 0u) {
        closed = game_guest_read_u8(r->ebx) == 0u;
        game_guest_push32(r->edi);
        if (closed) {
            r->edi = game_guest_read_u8(r->ebx + 5u);
            r->eax = r->edi - 1u;
            game_guest_write_u32(r->esp + 0x10u, r->edi);
            game_guest_write_u32(r->esp + 0x18u, r->eax);
            game_guest_write_u32(r->esp + 0x14u, r->ecx);
        } else {
            r->eax = game_guest_read_u8(r->ebx + 5u);
            --r->eax;
            game_guest_write_u32(r->esp + 0x10u, r->eax);
            game_guest_write_u32(r->esp + 0x18u, r->ecx);
            game_guest_write_u32(r->esp + 0x14u, 1u);
            r->edi = r->eax;
        }
        game_guest_write_u8(r->esp + 0x28u, 0xffu);
        if (game_guest_read_u8(r->ebp + 1u) != 0xffu) {
            game_guest_push32(r->esi);
            do {
                bool restore;

                r->eax = game_set_low8(r->eax, game_guest_read_u8(r->ebp));
                if (game_guest_read_u8(r->esp + 0x2cu) != (uint8_t)r->eax) {
                    game_guest_write_u8(r->esp + 0x2cu, (uint8_t)r->eax);
                    r->eax &= 0xffu;
                    r->eax = game_bone_matrix_select(r->eax, true, NULL);
                    r->ecx = r->eax;
                    game_call_pushed(0x0004fa36u, GAME_FN_MATRIX_LOAD);
                    collide_transform_nodes(0x0004fa57u);
                }
                if ((int32_t)r->edi > 0) {
                    r->ebp = game_guest_read_u32(r->esp + 0x18u);
                    r->ecx = game_guest_read_u32(r->esp + 0x1cu);
                    r->ebp *= 0x1cu;
                    r->ecx *= 0x1cu;
                    game_guest_write_u32(r->esp + 0x24u, r->edi);
                    do {
                        r->eax = game_guest_read_u32(r->ebx + 0x48u);
                        r->esi = game_guest_read_u32(r->ecx + r->eax + 0x14u);
                        r->edi = game_guest_read_u32(r->eax + r->ebp + 0x14u);
                        r->eax = game_guest_read_u8(r->ebx + 6u);
                        if ((int32_t)r->eax > 0) {
                            game_guest_write_u32(r->esp + 0x20u, r->eax);
                            do {
                                /* COMISS/JNC: unordered counts as unpinned. */
                                if (!(game_guest_read_f32(r->esi + 0x20u) >= CLOTH_PIN_FROZEN) &&
                                    !(game_guest_read_f32(r->edi + 0x20u) >= CLOTH_PIN_FROZEN)) {
                                    r->eax = game_guest_read_u32(r->esp + 0x10u);
                                    r->edx = game_guest_read_u8(r->eax + 1u);
                                    r->eax += 4u;
                                    game_guest_push32(r->eax);
                                    game_guest_push32(r->edi);
                                    game_guest_push32(r->esi);
                                    game_call_pushed(0x0004fad1u, game_guest_read_u32(
                                        GAME_GUEST_SEGMENT_SHAPE_HANDLERS + r->edx * 4u));
                                    r->esp += 0x0cu;
                                }
                                r->eax = game_guest_read_u32(r->esp + 0x20u);
                                r->esi += 0x40u;
                                r->edi += 0x40u;
                                --r->eax;
                                game_guest_write_u32(r->esp + 0x20u, r->eax);
                            } while (r->eax != 0u);
                        }
                        r->eax = game_guest_read_u32(r->esp + 0x24u);
                        r->ecx = r->ebp;
                        r->ebp += 0x1cu;
                        --r->eax;
                        game_guest_write_u32(r->esp + 0x24u, r->eax);
                    } while (r->eax != 0u);
                    r->edi = game_guest_read_u32(r->esp + 0x14u);
                    r->ebp = game_guest_read_u32(r->esp + 0x10u);
                }
                r->eax = game_set_low8(r->eax, game_guest_read_u8(r->ebp + 0x1du));
                r->ebp += 0x1cu;
                game_guest_write_u32(r->esp + 0x10u, r->ebp);
                restore = (uint8_t)r->eax == 0xffu;
                if (!restore) {
                    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esp + 0x2cu));
                    restore = (uint8_t)r->eax != game_guest_read_u8(r->ebp);
                }
                if (restore) {
                    r->ecx = game_guest_read_u8(r->esp + 0x2cu);
                    r->ecx = game_bone_matrix_select(r->ecx, false, &r->eax);
                    game_call_pushed(0x0004fb3eu, GAME_FN_MATRIX_LOAD);
                    collide_transform_nodes(0x0004fb59u);
                }
            } while (game_guest_read_u8(r->ebp + 1u) != 0xffu);
            r->esi = game_guest_pop32();
        }
        r->edi = game_guest_pop32();
    }
    r->ebp = game_guest_pop32();
    r->ebx = game_guest_pop32();
    r->esp += 0x18u;
    kernel_return_caller_cleanup(r->eax);
}

/* 0x0004fb80: cdecl (shapes *, float *point), ret 0. The single-node form of
   0x4f9a0: per run of entries on one bone, moves the point into bone space,
   calls g_pose_point_constraint_handlers[kind](point, params) per entry and
   moves it back. A null list or one starting at kind 0xff does nothing. */
static void fighter_cloth_point_collide(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    game_guest_push32(r->esi);
    r->esi = game_guest_read_u32(r->esp + 8u);
    if (r->esi != 0u) {
        r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi + 1u));
        game_guest_push32(r->ebx);
        r->ebx |= 0xffu;
        if ((uint8_t)r->eax != 0xffu) {
            game_guest_push32(r->edi);
            r->edi = game_guest_read_u32(r->esp + 0x14u);
            do {
                r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi));
                if ((uint8_t)r->ebx != (uint8_t)r->eax) {
                    r->ebx = game_set_low8(r->ebx, (uint8_t)r->eax);
                    r->eax = (uint8_t)r->ebx;
                    r->eax = game_bone_matrix_select(r->eax, true, NULL);
                    r->ecx = r->eax;
                    game_call_pushed(0x0004fbd2u, GAME_FN_MATRIX_LOAD);
                    r->ecx = r->edi;
                    game_call_pushed(0x0004fbd9u, GAME_FN_MATRIX_TRANSFORM_IN_PLACE);
                }
                r->eax = game_guest_read_u8(r->esi + 1u);
                r->ecx = r->esi + 4u;
                game_guest_push32(r->ecx);
                game_guest_push32(r->edi);
                game_call_pushed(0x0004fbe9u, game_guest_read_u32(
                    GAME_GUEST_POINT_SHAPE_HANDLERS + r->eax * 4u));
                r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi + 0x1du));
                r->esi += 0x1cu;
                r->esp += 8u;
                if ((uint8_t)r->eax == 0xffu || (uint8_t)r->ebx != game_guest_read_u8(r->esi)) {
                    r->eax = (uint8_t)r->ebx;
                    r->eax = game_bone_matrix_select(r->eax, false, NULL);
                    r->ecx = r->eax;
                    game_call_pushed(0x0004fc23u, GAME_FN_MATRIX_LOAD);
                    r->ecx = r->edi;
                    game_call_pushed(0x0004fc2au, GAME_FN_MATRIX_TRANSFORM_IN_PLACE);
                }
            } while (game_guest_read_u8(r->esi + 1u) != 0xffu);
            r->edi = game_guest_pop32();
        }
        r->ebx = game_guest_pop32();
    }
    r->esi = game_guest_pop32();
    kernel_return_caller_cleanup(r->eax);
}

RecompFunction recomp_cloth_collide_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0004ce80u: return cloth_segment_collide;
    case 0x0004d290u: return cloth_segment_collide_capsule;
    case 0x0004d4e0u: return cloth_segment_collide_sphere;
    case 0x0004d6d0u: return cloth_segment_collide_ellipsoid;
    case 0x0004d920u: return cloth_segment_collide_tapered_capsule;
    case 0x0004f9a0u: return fighter_cloth_grid_collide;
    case 0x0004fb80u: return fighter_cloth_point_collide;
    default: return NULL;
    }
}
