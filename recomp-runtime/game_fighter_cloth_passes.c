/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The segment relaxation and yaw limit passes of 0x51f20
   (fighter_cloth_strand_update), split from game_fighter_cloth.c. They run
   on its register file and guest frame under the same register-level
   rules: see that file for the frame and the strand layout. */
#include "game_fighter_cloth_passes.h"

enum {
    /* Yaw reference points: a slot byte, the high table and a fallback
       (indices < 0x20 index GAME_GUEST_FIGHTER_BONE_SPHERES at 0x8793f0). */
    GUEST_YAW_SLOT = 0x008504f0u,
    GUEST_YAW_POINTS_HIGH = 0x008503e8u,
    GUEST_YAW_POINT_NONE = 0x0085050cu
};

/* FMUL/FADD float [m]: ST0 op m, rounded as the x87 does. */
static void x87_fmul(float value)
{
    game_x87_set_st0(game_x87_round(game_x87_st0() * (double)value));
}

static void x87_fadd(float value)
{
    game_x87_set_st0(game_x87_round(game_x87_st0() + (double)value));
}

/* Four sin/cos calls of a turn about y: ST0 = cos*[a] - sin*[b] goes to
   [out], then ST0 = cos*[b] + sin*[a] is left on the x87 stack. */
static void cloth_turn_pair(RecompRegisters *r, uint32_t sp, uint32_t esp,
    const uint32_t return_addresses[4], uint32_t slot_a, uint32_t slot_b, uint32_t out)
{
    game_call_arg1(esp, return_addresses[0], GAME_FN_COS_U16, r->edi);
    x87_fmul(game_guest_read_f32(sp + slot_a));
    game_x87_fstp_f32(sp + 0x24u);
    game_call_arg1(esp - 4u, return_addresses[1], GAME_FN_SIN_U16, r->edi);
    x87_fmul(game_guest_read_f32(sp + slot_b));
    game_x87_set_st0(game_x87_round((double)game_guest_read_f32(sp + 0x24u) - game_x87_st0()));
    game_x87_fstp_f32(out);
    game_call_arg1(esp - 8u, return_addresses[2], GAME_FN_COS_U16, r->edi);
    x87_fmul(game_guest_read_f32(sp + slot_b));
    game_x87_fstp_f32(sp + 0x24u);
    game_call_arg1(esp - 0x0cu, return_addresses[3], GAME_FN_SIN_U16, r->edi);
    x87_fmul(game_guest_read_f32(sp + slot_a));
}

/* The forward (yaw) or inverse turn of a segment root and vector about y,
   all through the x87 as the original. Slots: x and the vector x/z copies
   differ between the two sequences. The vector's turned z is left in ST0. */
static void cloth_turn_segment(RecompRegisters *r, uint32_t sp, uint32_t slot_x,
    uint32_t slot_vx, uint32_t slot_vz, const uint32_t return_addresses[8])
{
    game_x87_push((double)game_guest_read_f32(r->esi + 8u));
    r->eax = game_guest_read_u32(r->esi);
    game_x87_set_st0(game_x87_round(game_x87_st0() - (double)game_guest_read_f32(sp + 0x48u)));
    game_guest_write_u32(sp + slot_x, r->eax);
    game_x87_fstp_f32(sp + 0x1cu);
    cloth_turn_pair(r, sp, sp, return_addresses, slot_x, 0x1cu, r->esi);
    x87_fadd(game_guest_read_f32(sp + 0x24u));
    x87_fadd(game_guest_read_f32(sp + 0x48u));
    game_x87_fstp_f32(r->esi + 8u);
    r->ecx = game_guest_read_u32(r->ebx);
    r->edx = game_guest_read_u32(r->esi + 0x1c8u);
    game_guest_write_u32(sp + slot_vx, r->ecx);
    game_guest_write_u32(sp + slot_vz, r->edx);
    cloth_turn_pair(r, sp, sp - 0x10u, return_addresses + 4, slot_vx, slot_vz, r->ebx);
    r->edi = game_guest_read_u32(sp + 0x18u);
    x87_fadd(game_guest_read_f32(sp + 0x24u));
}

static const uint32_t k_turn_forward_returns[8] = {
    0x00052e28u, 0x00052e39u, 0x00052e49u, 0x00052e57u,
    0x00052e85u, 0x00052e96u, 0x00052ea9u, 0x00052ebau
};
static const uint32_t k_turn_inverse_returns[8] = {
    0x00052f96u, 0x00052fa4u, 0x00052fb4u, 0x00052fc2u,
    0x00052feau, 0x00052ff8u, 0x0005300bu, 0x0005301cu
};

/* A yaw reference point: slot 0xff is the fallback, below 0x20 the low
   table indexed by the fighter's slot byte, else the high table. */
static uint32_t yaw_point(uint32_t slot_byte, uint32_t index)
{
    if (index == 0xffu) return GUEST_YAW_POINT_NONE;
    if (index < 0x20u) {
        return (((slot_byte << 5) + index) << 4) + GAME_GUEST_FIGHTER_BONE_SPHERES;
    }
    return ((index + slot_byte * 4u - 0x20u) << 4) + GUEST_YAW_POINTS_HIGH;
}

/* 0x52027-0x521a6: the yaw limit setup for a strand with a limit record. */
void game_cloth_yaw_setup(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    const float x2 = 0.0f;
    float x0;
    float x1;
    uint32_t al;
    uint32_t dl;
    uint32_t bl;

    r->eax &= 0xffu;
    x0 = (float)(int32_t)r->eax;
    x0 = x0 * game_guest_read_f32(r->edi + 0x28u);
    x1 = x0 > x2 ? x0 : x2 - x0;
    if (x1 > game_guest_read_f32(r->edi + 0x20u)) {
        game_guest_write_u8(r->esi + 8u, 1u);
        x0 = game_guest_read_f32(r->edi + 0x30u);
        r->eax = game_set_ah(r->eax, game_ucomiss_ah(x0, x2));
        if (!(x0 == x2)) game_guest_write_u8(r->esi + 9u, 1u);
    }
    r->ecx = game_bone_matrix_select(r->ecx, true, &r->eax);
    game_call_at(sp, 0x00052085u, GAME_FN_MATRIX_LOAD, NULL, 0u);

    /* The strand's facing: the turned difference of two reference points. */
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->edi + 0x18u));
    r->ebx = game_set_low8(r->ebx, game_guest_read_u8(GUEST_YAW_SLOT));
    al = r->eax & 0xffu;
    bl = r->ebx & 0xffu;
    if (al != 0xffu) {
        if (al < 0x20u) r->eax = al;
        else r->edx = al;
    }
    r->ecx = yaw_point(bl, al);
    r->edx = game_set_low8(r->edx, game_guest_read_u8(r->edi + 0x19u));
    dl = r->edx & 0xffu;
    if (dl != 0xffu) r->edx = dl;
    r->eax = yaw_point(bl, dl);
    game_guest_vec4_op(sp + 0xd0u, r->eax, r->ecx, true);
    r->eax = sp + 0xd0u;
    game_transform_at(sp, 0x00052114u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO, r->eax, r->eax);
    r->ecx = game_guest_read_u32(sp + 0xd8u);
    r->edx = game_guest_read_u32(sp + 0xd0u);
    game_call_at(sp, 0x00052129u, GAME_FN_ATAN2_U16, (const uint32_t[]){ r->edx, r->ecx }, 2u);
    r->eax &= 0xffffu;
    if ((int32_t)r->eax > 0x8000) r->eax += 0xffff0000u;
    game_guest_write_u32(sp + 0x5cu, r->eax);
    if (0.0f > game_guest_read_f32(r->edi + 0x28u)) {
        r->eax = (r->eax + 0xffff8000u) & 0xffffu;
        if ((int32_t)r->eax > 0x8000) r->eax += 0xffff0000u;
        game_guest_write_u32(sp + 0x5cu, r->eax);
    }
    r->ecx = game_guest_read_u32(entry + 8u);
    r->edx = game_set_low8(r->edx, game_guest_read_u8(r->esi + 5u));
    game_guest_write_u32(sp + r->ecx * 4u + 0xf0u, r->eax);
    r->ecx = game_guest_read_u32(r->esi + 0x50u);
    r->eax = sp + 0x110u;
    dl = r->edx & 0xffu;
    if (dl == 0u) return;

    /* One axis component of every root, chosen by the record's first word. */
    r->ebx = game_guest_read_u32(r->edi);
    for (r->esi = dl; r->esi != 0u; --r->esi) {
        r->edx = r->ebx;
        if (r->edx <= 2u) {
            r->edx = game_guest_read_u32(r->ecx + r->edx * 4u);
            game_guest_write_u32(r->eax, r->edx);
        } else {
            r->edx -= 2u;
        }
        r->eax += 4u;
        r->ecx += 0x10u;
    }
}

/* The shared pair relaxation of 0x52810, 0x52992 and 0x52b50. d = (root_b
   + vector_b) - (root_a + vector_a) was formed by the caller in x0..x2; its
   components are spilled at sp+slots[0..2]. When the pair is stretched (or
   g_cloth_always_pull is set), d * (length - rest) * 0.5 / length, a zero
   length read as 1, comes off vector a's lanes and then goes onto vector
   b's. Vector a and b alias only in a one-segment closed chain, where every
   a write precedes the b reads, as in the original. Bit n of scaled_first
   is set where lane n's ADDSS takes the scaled d as its first operand. */
static void cloth_relax_pair(RecompRegisters *r, uint32_t sp, float x0, float x1,
    float x2, const uint32_t slots[3], uint32_t return_address, uint32_t a,
    uint32_t b, unsigned scaled_first)
{
    const float x3 = ((x2 * x2) + (x1 * x1)) + (x0 * x0);
    float scale;
    float scaled[3];

    game_guest_write_f32(sp + slots[2], x2);
    game_guest_write_f32(sp + slots[1], x1);
    game_guest_write_f32(sp + slots[0], x0);
    game_call_arg1(sp, return_address, GAME_FN_FAST_SQRT, game_f32_to_bits(x3));
    game_x87_fstp_f32(sp + 0x2cu);
    r->eax = game_guest_read_u32(GAME_GUEST_CLOTH_ALWAYS_PULL);
    x1 = game_guest_read_f32(sp + 0x2cu);
    if (r->eax == 0u && !(x1 > game_guest_read_f32(sp + 0x4cu))) return;

    r->eax = game_set_ah(r->eax,
        game_ucomiss_ah(x1, game_guest_read_f32(GAME_GUEST_F32_ZERO_ADDR)));
    if (x1 == game_guest_read_f32(GAME_GUEST_F32_ZERO_ADDR)) {
        x1 = game_guest_read_f32(GAME_GUEST_F32_ONE_ADDR);
    }
    scale = ((x1 - game_guest_read_f32(sp + 0x4cu)) *
        game_guest_read_f32(GAME_GUEST_F32_HALF_ADDR)) / x1;
    for (unsigned lane = 0u; lane < 3u; ++lane) {
        scaled[lane] = scale * game_guest_read_f32(sp + slots[lane]);
    }
    for (unsigned lane = 0u; lane < 3u; ++lane) {
        game_guest_dec_f32(a + lane * 4u, scaled[lane]);
    }
    for (unsigned lane = 0u; lane < 3u; ++lane) {
        const uint32_t address = b + lane * 4u;
        const float value = game_guest_read_f32(address);

        game_guest_write_f32(address, ((scaled_first >> lane) & 1u) != 0u
            ? scaled[lane] + value : value + scaled[lane]);
    }
}

/* 0x527cc-0x52cac: segment distance relaxation. */
void game_cloth_relax(RecompRegisters *r, uint32_t sp)
{
    float x0, x1, x2, x3;

    if (game_guest_read_u8(r->ebx) == 0u) {
        /* Closed chain: every point against its predecessor, wrapping. */
        r->ecx = game_guest_read_u8(r->ebx + 5u);
        r->edi = r->ecx << 4;
        r->eax = r->edi + (GAME_GUEST_CLOTH_ROOTS - 0x10u);
        r->edi = r->edi + (GAME_GUEST_CLOTH_VECTORS - 0x10u);
        if ((int32_t)r->ecx <= 0) return;
        r->esi = GAME_GUEST_CLOTH_VECTORS + 4u;
        game_guest_write_u32(sp + 0x1cu, r->ecx);
        do {
            x0 = game_guest_read_f32(r->esi - 4u);
            x1 = game_guest_read_f32(r->edi) + game_guest_read_f32(r->eax);
            x0 = x0 + game_guest_read_f32(r->esi - 0x1c4u);
            x2 = game_guest_read_f32(r->eax + 4u) + game_guest_read_f32(r->edi + 4u);
            x3 = game_guest_read_f32(r->eax + 8u) + game_guest_read_f32(r->edi + 8u);
            x0 = x0 - x1;
            x1 = game_guest_read_f32(r->esi - 0x1c0u) + game_guest_read_f32(r->esi);
            x1 = x1 - x2;
            x2 = game_guest_read_f32(r->esi + 4u) + game_guest_read_f32(r->esi - 0x1bcu);
            r->ebx = r->esi - 4u;
            x2 = x2 - x3;
            cloth_relax_pair(r, sp, x0, x1, x2, (const uint32_t[]){ 0xa8u, 0x94u, 0xb8u },
                0x000528a4u, r->ebx, r->edi, 0u);
            r->ecx = game_guest_read_u32(sp + 0x1cu);
            r->eax = r->esi - 0x1c4u;
            r->esi += 0x10u;
            r->ecx -= 1u;
            r->edi = r->ebx;
            game_guest_write_u32(sp + 0x1cu, r->ecx);
        } while (r->ecx != 0u);
        return;
    }

    /* Open chain: byte +0x07 pairs forwards from the root... */
    r->edi = game_guest_read_u8(r->ebx + 7u);
    if ((int32_t)r->edi > 0) {
        r->esi = GAME_GUEST_CLOTH_ROOTS + 0x18u;
        game_guest_write_u32(sp + 0x1cu, r->edi);
        do {
            x0 = game_guest_read_f32(r->esi - 0x18u);
            x1 = game_guest_read_f32(r->esi - 8u) + game_guest_read_f32(r->esi + 0x1b8u);
            x0 = x0 + game_guest_read_f32(r->esi + 0x1a8u);
            x2 = game_guest_read_f32(r->esi - 4u) + game_guest_read_f32(r->esi + 0x1bcu);
            x3 = game_guest_read_f32(r->esi + 0x1c0u) + game_guest_read_f32(r->esi);
            x0 = x0 - x1;
            x1 = game_guest_read_f32(r->esi - 0x14u) + game_guest_read_f32(r->esi + 0x1acu);
            x1 = x1 - x2;
            x2 = game_guest_read_f32(r->esi - 0x10u) + game_guest_read_f32(r->esi + 0x1b0u);
            x2 = x2 - x3;
            cloth_relax_pair(r, sp, x0, x1, x2, (const uint32_t[]){ 0x9cu, 0x8cu, 0xa4u },
                0x00052a2eu, r->esi + 0x1a8u, r->esi + 0x1b8u, 2u);
            r->eax = game_guest_read_u32(sp + 0x1cu) - 1u;
            r->esi += 0x10u;
            game_guest_write_u32(sp + 0x1cu, r->eax);
        } while (r->eax != 0u);
    }

    /* ...and the rest backwards from the tip. */
    r->eax = game_guest_read_u8(r->ebx + 5u);
    r->ebx = r->eax << 4;
    r->eax -= r->edi;
    r->ecx = r->ebx + (GAME_GUEST_CLOTH_ROOTS - 0x10u);
    r->eax -= 1u;
    game_guest_write_u32(sp + 0x18u, r->ecx);
    r->ebx = r->ebx + (GAME_GUEST_CLOTH_VECTORS - 0x10u);
    if ((int32_t)r->eax <= 0) return;
    r->edi = r->ecx;
    r->esi = r->ebx - 8u;
    r->edi -= 8u;
    game_guest_write_u32(sp + 0x1cu, r->eax);
    do {
        r->edx = game_guest_read_u32(sp + 0x18u);
        x0 = game_guest_read_f32(r->ebx);
        x1 = game_guest_read_f32(r->edi - 8u) + game_guest_read_f32(r->esi - 8u);
        x0 = x0 + game_guest_read_f32(r->edx);
        x2 = game_guest_read_f32(r->edi - 4u) + game_guest_read_f32(r->esi - 4u);
        x3 = game_guest_read_f32(r->edi) + game_guest_read_f32(r->esi);
        x0 = x0 - x1;
        x1 = game_guest_read_f32(r->edi + 0x0cu) + game_guest_read_f32(r->esi + 0x0cu);
        x1 = x1 - x2;
        x2 = game_guest_read_f32(r->edi + 0x10u) + game_guest_read_f32(r->esi + 0x10u);
        x2 = x2 - x3;
        cloth_relax_pair(r, sp, x0, x1, x2, (const uint32_t[]){ 0xb4u, 0xacu, 0xbcu },
            0x00052bdbu, r->ebx, r->esi - 8u, 6u);
        r->ecx = game_guest_read_u32(sp + 0x18u) - 0x10u;
        r->edi -= 0x10u;
        r->ebx -= 0x10u;
        r->esi -= 0x10u;
        r->eax = game_guest_read_u32(sp + 0x1cu) - 1u;
        game_guest_write_u32(sp + 0x18u, r->ecx);
        game_guest_write_u32(sp + 0x1cu, r->eax);
    } while (r->eax != 0u);
}

/* 0x52d38-0x5304f, one segment of the yaw limit pass. EDI points at the
   segment's yaw component (sp+0x110 array), ESI at its root and EBX at
   its vector. */
static void cloth_yaw_segment(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    float x0 = 0.0f;
    float x1, x2, x3;

    r->ecx = game_guest_read_u32(entry + 4u);
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->ecx + 8u));
    game_guest_write_u32(sp + 0x1cu, 0u);
    if ((r->eax & 0xffu) != 0u) {
        r->eax = game_guest_read_u32(sp + 0x50u);
        x1 = game_guest_read_f32(r->edi);
        x3 = game_guest_read_f32(r->eax + 0x20u);
        x2 = game_guest_read_f32(r->eax + 0x24u);
        if (!(x1 > x0)) x1 = x0 - game_guest_read_f32(r->edi);
        if (x1 > x3) {
            x1 = game_guest_read_f32(r->edi);
            if (!(x1 > x0)) x1 = x0 - game_guest_read_f32(r->edi);
            game_guest_write_f32(sp + 0x48u, x1);
            if (x1 > x2) {
                x1 = x2;
                game_guest_write_f32(sp + 0x48u, x1);
            }
            r->edx = game_guest_read_u32(sp + 0x50u);
            if (x0 > game_guest_read_f32(r->edx + 0x28u)) game_guest_write_f32(sp + 0x48u, x0 - x1);
            r->eax = game_guest_read_u32(sp + 0x18u);
            r->edi = game_guest_read_u32(sp + 0x5cu);
            x1 = game_guest_read_f32(r->eax);
            game_guest_write_u32(sp + 0x84u, r->edi);
            if (!(x1 > x0)) x1 = x0 - game_guest_read_f32(r->eax);
            if (x2 > x1) {
                x1 = game_guest_read_f32(r->eax);
                if (x1 > x0) x0 = x1;
                else x0 = x0 - game_guest_read_f32(r->eax);
                x0 = x0 - x3;
                x2 = x2 - x3;
                x1 = (float)(int32_t)r->edi;
                x0 = x0 / x2;
                x0 = x0 * x1;
                r->edi = (uint32_t)game_cvttss2si(x0);
                game_guest_write_u32(sp + 0x84u, r->edi);
            }
            cloth_turn_segment(r, sp, 0x80u, 0x74u, 0x7cu, k_turn_forward_returns);
            x0 = 0.0f;
            game_guest_write_u32(sp + 0x1cu, 1u);
            game_x87_fstp_f32(r->esi + 0x1c8u);
        }
    }

    /* Clamp the chosen vector component against the record's +0x28. */
    r->ecx = game_guest_read_u32(sp + 0x50u);
    r->eax = game_guest_read_u32(r->ecx);
    switch (r->eax) {
    case 0u: r->eax = r->ebx; game_guest_write_u32(sp + 0x60u, r->eax); break;
    case 1u: r->eax = r->esi + 0x1c4u; game_guest_write_u32(sp + 0x60u, r->eax); break;
    case 2u: r->eax = r->esi + 0x1c8u; game_guest_write_u32(sp + 0x60u, r->eax); break;
    default: r->eax = game_guest_read_u32(sp + 0x60u); break;
    }
    {
        float x2b;

        x1 = game_guest_read_f32(r->edi);
        x2b = game_guest_read_f32(r->ecx + 0x28u);
        x3 = game_guest_read_f32(r->ecx + 0x28u);
        x2b = x2b + game_guest_read_f32(r->edi);
        x1 = x1 + game_guest_read_f32(r->eax);
        game_guest_write_f32(r->edi, x1);
        if ((x3 >= x0 && x2b > x1) ||
            (x0 > game_guest_read_f32(r->ecx + 0x28u) && x1 > x2b)) {
            x0 = x2b - x1;
            x0 = x0 + game_guest_read_f32(r->eax);
            game_guest_write_f32(r->eax, x0);
            game_guest_write_f32(r->edi, x2b);
        }
    }

    r->eax = game_guest_read_u32(sp + 0x44u);
    r->ecx = game_guest_read_u32(r->eax);
    r->edx = game_guest_read_u32(sp + 0x50u);
    game_call_at(sp, 0x00052f67u, GAME_FN_TWIST_LIMIT,
        (const uint32_t[]){ r->edx, r->ecx, r->esi, r->ebx }, 4u);
    r->eax = game_guest_read_u32(sp + 0x1cu);
    if (r->eax == 0u) return;
    r->edi = 0u - game_guest_read_u32(sp + 0x84u);
    cloth_turn_segment(r, sp, 0x64u, 0x54u, 0x70u, k_turn_inverse_returns);
    game_x87_fstp_f32(r->esi + 0x1c8u);
}

/* 0x52cb2-0x530aa: the yaw limit pass, in the strand's bone space. */
void game_cloth_yaw_pass(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    r->esi = game_guest_read_u32(entry + 4u);
    r->edi = game_guest_read_u32(r->esi + 0x48u);
    r->eax = sp + 0x110u;
    game_guest_write_u32(sp + 0x18u, r->eax);
    r->eax = game_bone_matrix_select(game_guest_read_u8(r->esi + 2u), true, &r->ecx);
    r->ecx = r->eax;
    game_call_at(sp, 0x00052cf9u, GAME_FN_MATRIX_LOAD, NULL, 0u);
    r->eax = game_guest_read_u8(r->esi + 5u);
    if ((int32_t)r->eax > 0) {
        r->edi += 0x10u;
        game_guest_write_u32(sp + 0x44u, r->edi);
        r->edi = game_guest_read_u32(sp + 0x18u);
        r->esi = GAME_GUEST_CLOTH_ROOTS;
        game_guest_write_u32(sp + 0x2cu, r->eax);
        do {
            game_transform_at(sp, 0x00052d29u, GAME_FN_MATRIX_TRANSFORM_POINT, r->esi, r->esi);
            r->ebx = r->esi + 0x1c0u;
            game_transform_at(sp, 0x00052d38u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO,
                r->ebx, r->ebx);
            cloth_yaw_segment(r, sp, entry);
            r->ecx = game_guest_read_u32(sp + 0x44u) + 0x1cu;
            r->edi += 4u;
            r->esi += 0x10u;
            r->eax = game_guest_read_u32(sp + 0x2cu) - 1u;
            game_guest_write_u32(sp + 0x18u, r->edi);
            game_guest_write_u32(sp + 0x44u, r->ecx);
            game_guest_write_u32(sp + 0x2cu, r->eax);
        } while (r->eax != 0u);
    }

    r->edi = game_guest_read_u32(entry + 4u);
    r->esi = GAME_GUEST_CLOTH_ROOTS;
    r->eax = game_bone_matrix_select(game_guest_read_u8(r->edi + 2u), false, &r->ecx);
    r->ecx = r->eax;
    game_call_at(sp, 0x00053087u, GAME_FN_MATRIX_LOAD, NULL, 0u);
    r->edi = game_guest_read_u8(r->edi + 5u);
    if ((int32_t)r->edi <= 0) return;
    do {
        game_transform_at(sp, 0x00053099u, GAME_FN_MATRIX_TRANSFORM_POINT, r->esi, r->esi);
        game_transform_at(sp, 0x000530a6u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO, r->esi + 0x1c0u,
            r->esi + 0x1c0u);
        r->esi += 0x10u;
        r->edi -= 1u;
    } while (r->edi != 0u);
}
