/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter accessory item update 0x53680. It keeps the lifted
   function's guest RAM writes, register results, float rounding and stack
   image (game code reads leftover stack and rollback compares all of guest
   memory): every local stays in its guest frame slot at the original's
   [ESP + n] offset, and the guest registers go through each call exactly as
   the original drives them. Not reproduced: XMM registers at call boundaries
   (no callee reads them) and stale x87 slots below the stack top. */
#include "game_decomp_abi.h"

/* The guest register file this body drives. */
static RecompRegisters *const cpu = &recomp_runtime.registers;

/* CALL target and pop the float it returns in st(0). */
static double call_st0(uint32_t return_address, uint32_t target)
{
    game_call_pushed(return_address, target);
    return game_x87_pop();
}

/* CALL target, then FMUL float [addr] on st(0): read memory after the call. */
static double call_fmul(uint32_t ret, uint32_t target, uint32_t addr)
{
    const double st0 = call_st0(ret, target);
    return game_x87_round(st0 * (double)game_guest_read_f32(addr));
}

/* Guest stack slot at [ESP + offset], item field at [ESI + offset]. */
#define AT(offset) (cpu->esp + (uint32_t)(offset))
#define ITEM(offset) (cpu->esi + (uint32_t)(offset))

/* Fighter state records (0x94 bytes each), move frame and item globals. */
#define FIGHTER_STATE 0x0087ae30u
#define FIGHTER_MOVE_FRAME 0x00df3e2cu
#define ITEM_RESET_FLAG 0x0087d225u
#define ITEM_AIRBORNE 0x00850508u
#define STAGE_SNAPSHOT 0x00877c20u
#define FIGHTER_BONE_CURSOR 0x00877ca4u
#define FIGHTER_BONE_MOTION 0x008783f0u
#define ITEM_CAPSULES 0x0064c02cu
#define FN_STAGE_HEIGHT_AT 0x0004b810u /* (x, z) -> stage height in st(0) */

/* ── 0x53680: fighter_accessory_item_update(fighter, slot, item *) ───────
   One accessory item (hat, ribbon, and so on) per call: it follows its
   fighter's bone while attached or held, is knocked off by hits, then flies
   with gravity, pushes out of both fighters' bone capsules, bounces off stage
   walls and lands on the ground, and is drawn when visible. cdecl, ret 0.

   The item record (ESI):
     +0x00 u8  owner mode: 1 held by a fighter, 2 dropped, 3 disabled
     +0x01 u8  state: 0 resting, 1 held, 2 flying, 4 snatched, 5 thrown, 6 picked up
     +0x02 u8  attach matrix (0x4b870 index), +0x03 u8 rebuild limb axes
     +0x04 u8  damage needed to knock it off
     +0x05 u8  has local offset (+0x40), +0x06 u8 has local rotation
     +0x07 u8  stage id at launch, +0x08 u8 stage snapshot at launch
     +0x0a u16 model index, +0x0c/0e/10 u16 local rotation x, y, z
     +0x12/14/16 u16 world rotation x, y, z (written by the draw)
     +0x18/1c/20 i32 spin x, y, z (u16 angle units per frame)
     +0x24 f32 throw speed offset, +0x28 throw speed scale
     +0x2c gravity, +0x30 restitution, +0x34 radius, +0x38 rest height
     +0x40 vec3 local offset, +0x50 vec3 velocity, +0x60 vec3 last position
     +0x70 vec3 position
   Its frame keeps the item matrix at [ESP + 0x80] (position in row 3 at
   0xb0) and the working position at 0x1c (x), 0x24 (y), 0x18 (z). */

/* MOVZX/PUSH/CALL rotate z, y, x by three u16 angles, then ADD ESP,0xc. */
static void rotate_zyx(uint32_t az, uint32_t ay, uint32_t ax, uint32_t return_z)
{
    cpu->eax = game_guest_read_u16(az);
    game_guest_push32(cpu->eax);
    game_call_pushed(return_z, GAME_FN_MATRIX_ROTATE_Z);
    cpu->ecx = game_guest_read_u16(ay);
    game_guest_push32(cpu->ecx);
    game_call_pushed(return_z + 0x0au, GAME_FN_MATRIX_ROTATE_Y);
    cpu->edx = game_guest_read_u16(ax);
    game_guest_push32(cpu->edx);
    game_call_pushed(return_z + 0x14u, GAME_FN_MATRIX_ROTATE_X);
    cpu->esp += 0x0cu;
}

/* The friction step the original inlines: moves v toward zero by step and
   stops at zero, in the original's compare order (a NaN takes the second
   branch and survives). */
static float approach_zero(float value, float step)
{
    if (0.0f > value) return (value += step) > 0.0f ? 0.0f : value;
    return 0.0f > (value -= step) ? 0.0f : value;
}

/* 0x54806: state 0, resting. A fighter in move 0xd6 past frame 15 picks the
   item up. */
static void item_state_resting(void)
{
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    if ((cpu->eax & 0xffu) != 0u) return;
    if (game_guest_read_u8(cpu->edi + 1u) != 6u) return;
    game_guest_push32(cpu->edi);
    game_call_pushed(0x00054823u, 0x00110470u);
    cpu->esp += 4u;
    if ((cpu->eax & 0xffu) == 0u) return;
    if (game_guest_read_u8(cpu->esi) != 1u) return;
    if (game_guest_read_u16(cpu->edi + 0x32u) != 0xd6u) return;
    if (game_guest_read_u8(cpu->edi + 0x37u) != 0x0du) return;
    cpu->edx = game_guest_read_u32(AT(0x10));
    cpu->eax = game_guest_read_u16(cpu->edx * 2u + FIGHTER_MOVE_FRAME) - 1u;
    if ((int32_t)cpu->eax < 0x0f) return;
    game_guest_write_u8(ITEM(1), 6u);
}

/* 0x53872: the holder was thrown: launch the item with the other fighter's
   bone velocity plus its own motion since last frame, its speed clamped. */
static void item_held_throw(void)
{
    float x0, x1, x2, x3;
    double value;

    x3 = game_guest_read_f32(AT(0xb0)) - game_guest_read_f32(ITEM(0x60));
    cpu->ebx ^= 1u;
    cpu->ecx = cpu->ebx & 0xffu;
    cpu->eax = game_guest_read_u8(cpu->ecx + FIGHTER_BONE_CURSOR);
    cpu->ecx <<= 5;
    cpu->eax = ((cpu->eax + cpu->ecx) << 5) + FIGHTER_BONE_MOTION;
    x0 = game_guest_read_f32(cpu->eax) - game_guest_read_f32(cpu->eax + 0x10u);
    x1 = game_guest_read_f32(cpu->eax + 4u) - game_guest_read_f32(cpu->eax + 0x14u);
    x2 = game_guest_read_f32(cpu->eax + 8u) - game_guest_read_f32(cpu->eax + 0x18u);
    x3 = x3 + x0;
    x0 = game_guest_read_f32(AT(0xb4)) - game_guest_read_f32(ITEM(0x64));
    x0 = x0 + x1;
    game_guest_write_f32(AT(0x74), x0);
    x0 = game_guest_read_f32(AT(0xb8)) - game_guest_read_f32(ITEM(0x68));
    x0 = x0 + x2;
    cpu->ecx = AT(0x70);
    game_guest_write_f32(AT(0x70), x3);
    game_guest_write_f32(AT(0x78), x0);
    value = game_x87_round(call_st0(0x000538fau, GAME_FN_VEC3_LENGTH)
        - (double)game_guest_read_f32(ITEM(0x24)));
    value = game_x87_round(value * (double)game_guest_read_f32(ITEM(0x28)));
    game_guest_write_f32(AT(0x10), (float)value);
    if ((double)0.0001f > value) {
        game_guest_write_f32(AT(0x10), 0.0001f);
    } else if (game_guest_read_f32(AT(0x10)) > 0.075f) {
        game_guest_write_f32(AT(0x10), 0.075f);
    }
    cpu->eax = game_guest_read_u32(AT(0x10));
    game_guest_push32(cpu->eax);
    cpu->ecx = AT(0x74);
    game_guest_push32(cpu->ecx);
    game_call_pushed(0x00053942u, GAME_FN_VEC3_SET_LENGTH);
    cpu->eax = game_guest_read_u32(AT(0x78));
    cpu->ecx = game_guest_read_u32(AT(0x7c));
    cpu->edx = ITEM(0x50);
    game_guest_write_u32(cpu->edx, cpu->eax);
    cpu->eax = game_guest_read_u32(AT(0x80));
    game_guest_write_u32(cpu->edx + 4u, cpu->ecx);
    game_guest_write_u32(ITEM(0x60), game_guest_read_u32(AT(0xb8)));
    game_guest_write_u32(cpu->edx + 8u, cpu->eax);
    cpu->eax = 0x222u;
    game_guest_write_u32(ITEM(0x64), game_guest_read_u32(AT(0xbc)));
    game_guest_write_u32(ITEM(0x68), game_guest_read_u32(AT(0xc0)));
    cpu->esp += 8u;
    game_guest_write_u32(ITEM(0x18), 0x71cu);
    game_guest_write_u32(ITEM(0x1c), cpu->eax);
    game_guest_write_u32(ITEM(0x20), cpu->eax);
}

/* 0x537c4: state 1 with owner mode 1. */
static void item_held_by_fighter(uint32_t frame_pointer)
{
    if (game_guest_read_u8(cpu->edi + 1u) == 6u) {
        game_guest_push32(cpu->edi);
        game_call_pushed(0x000537d0u, 0x00110470u);
        cpu->esp += 4u;
        if ((cpu->eax & 0xffu) != 0u && game_guest_read_u16(cpu->edi + 0x32u) == 0xdcu &&
            game_guest_read_u8(cpu->edi + 0x37u) == 0x0du) {
            cpu->eax = game_guest_read_u32(AT(0x10));
            cpu->ecx = game_guest_read_u16(cpu->eax * 2u + FIGHTER_MOVE_FRAME) - 1u;
            if (cpu->ecx == 0x0fu) {
                /* Snatched: keep the hand matrix as the item's slot matrix. */
                cpu->ecx = 0u;
                game_call_pushed(0x000537feu, GAME_FN_MATRIX_PUSH);
                cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(cpu->edi + 0x3eu));
                cpu->ecx = game_bone_matrix_select((cpu->eax & 0xffu) != 0u ? 5u : 11u, true, NULL);
                game_call_pushed(0x0005381eu, 0x00285260u);
                cpu->ecx = (game_guest_read_u8(frame_pointer + 0x0cu) << 6) + 0x0080b6a0u;
                game_call_pushed(0x00053830u, GAME_FN_MATRIX_STORE);
                cpu->ecx = 1u;
                game_call_pushed(0x0005383au, GAME_FN_MATRIX_POP);
                game_guest_write_u8(ITEM(1), 4u);
                return;
            }
        }
    }
    if (game_guest_read_u8(cpu->edi + 0x37u) == 9u) {
        bool knocked = game_guest_read_u8(cpu->edi + 0x4fu) == 3u;

        if (!knocked) {
            cpu->edx = game_guest_read_u32(AT(0x10));
            game_guest_push32(cpu->edx);
            game_call_pushed(0x0005385du, 0x0010f3c0u);
            cpu->esp += 4u;
            knocked = cpu->eax == 0u;
        }
        if (knocked) {
            if (game_guest_read_u8(cpu->edi + 0x5du) == 1u) {
                item_held_throw();
                return;
            }
            /* 0x539a0: enough damage this hit knocks the item off. */
            cpu->eax = game_set_low16(cpu->eax, game_guest_read_u16(cpu->edi + 0x26u));
            if ((cpu->eax & 0xffffu) == 0u) return;
            cpu->ecx = game_guest_read_u16(cpu->edi + 0x2cu);
            cpu->edx = cpu->eax & 0xffffu;
            cpu->eax = game_guest_read_u8(ITEM(4));
            cpu->ecx += cpu->edx;
            if ((int32_t)cpu->ecx < (int32_t)cpu->eax) return;
            cpu->ecx = game_set_low8(cpu->ecx, game_guest_read_u8(AT(0x28)));
            game_guest_write_u8(ITEM(7), (uint8_t)cpu->ecx);
            cpu->edx = game_set_low8(cpu->edx, game_guest_read_u8(STAGE_SNAPSHOT));
            game_guest_write_u8(ITEM(8), (uint8_t)cpu->edx);
            game_guest_write_u8(ITEM(1), 2u);
            return;
        }
    }
    /* 0x539db: remember where the item is. */
    cpu->ecx = ITEM(0x60);
    game_call_pushed(0x000539e3u, GAME_FN_MATRIX_GET_TRANSLATION);
}

/* 0x53735: state 1, held: follow the holder's matrix. */
static void item_state_held(uint32_t frame_pointer)
{
    uint32_t mode;

    cpu->eax = game_guest_read_u8(frame_pointer + 0x0cu);
    game_guest_write_u8(cpu->eax + ITEM_AIRBORNE, 0u);
    cpu->edx = game_guest_read_u8(ITEM(2));
    game_guest_push32(cpu->edx);
    game_call_pushed(0x0005374au, 0x0004b870u);
    cpu->esp += 4u;
    cpu->ecx = cpu->eax;
    game_call_pushed(0x00053754u, GAME_FN_MATRIX_LOAD);
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(ITEM(5)));
    if ((cpu->eax & 0xffu) != 0u) {
        cpu->ecx = ITEM(0x40);
        game_call_pushed(0x00053763u, GAME_FN_MATRIX_TRANSLATE_VEC3);
    }
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(ITEM(6)));
    if ((cpu->eax & 0xffu) != 0u) {
        rotate_zyx(ITEM(0x10), ITEM(0x0e), ITEM(0x0c), 0x00053774u);
    }
    cpu->ecx = AT(0x80);
    game_call_pushed(0x00053797u, GAME_FN_MATRIX_STORE);
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    if ((cpu->eax & 0xffu) != 0u) return;
    mode = game_guest_read_u8(cpu->esi);
    cpu->eax = mode - 1u;
    if (mode == 1u) {
        item_held_by_fighter(frame_pointer);
        return;
    }
    cpu->eax = mode - 2u;
    if (mode == 2u && game_guest_read_u8(cpu->esi - 0x7fu) != 1u) game_guest_write_u8(ITEM(1), 0u);
}

/* 0x53a60-0x53c18: pushes the item at 0x1c/0x24/0x18 out of one capsule
   between two bone spheres of the fighter at EBX; EDI walks ITEM_CAPSULES
   ({u8 a, u8 b, u16 pad, f32 radius}, EDI at the radius). */
static void item_capsule_push(void)
{
    float x0, x1, x2, x3, x4, x5, x6, x7;
    double length;

    cpu->ecx = game_guest_read_u8(cpu->edi - 3u);
    cpu->eax = game_guest_read_u8(cpu->edi - 4u) << 4;
    x5 = game_guest_read_f32(cpu->eax + cpu->ebx);
    x6 = game_guest_read_f32(cpu->eax + cpu->ebx + 4u);
    x0 = game_guest_read_f32(cpu->eax + cpu->ebx + 8u);
    x0 = x0 - game_guest_read_f32(AT(0x18));
    x5 = x5 - game_guest_read_f32(AT(0x1c));
    x6 = x6 - game_guest_read_f32(AT(0x24));
    cpu->eax += cpu->ebx;
    cpu->ecx <<= 4;
    x1 = game_guest_read_f32(cpu->ecx + cpu->ebx) - game_guest_read_f32(cpu->eax);
    x2 = game_guest_read_f32(cpu->ecx + cpu->ebx + 4u);
    x3 = game_guest_read_f32(cpu->ecx + cpu->ebx + 8u);
    x2 = x2 - game_guest_read_f32(cpu->eax + 4u);
    x3 = x3 - game_guest_read_f32(cpu->eax + 8u);
    cpu->ecx += cpu->ebx;
    cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(x1, 0.0f));
    game_guest_write_f32(AT(0x10), x0);
    if (x1 == 0.0f) {
        cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(x2, 0.0f));
        if (x2 == 0.0f) {
            cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(x3, 0.0f));
            if (x3 == 0.0f) return;
        }
    }

    /* The closest point of the segment, t clamped to [0, 1]. */
    x7 = x3 * x0;
    x0 = x2 * x6;
    x7 = x7 + x0;
    x0 = x1 * x5;
    x7 = x7 + x0;
    x0 = x3 * x3;
    x4 = x2 * x2;
    x0 = x0 + x4;
    x4 = x1 * x1;
    x0 = x0 + x4;
    x4 = 0.0f;
    x7 = x7 / x0;
    x0 = x4 - x7;
    if (x4 > x0) {
        x0 = x4;
    } else {
        x4 = 1.0f;
        if (x0 > x4) x0 = x4;
    }
    x4 = x0 * x1;
    x1 = x0;
    x0 = x0 * x3;
    x0 = x0 + game_guest_read_f32(AT(0x10));
    x1 = x1 * x2;
    x2 = x0 * x0;
    game_guest_write_f32(AT(0x14), x0);
    x1 = x1 + x6;
    x4 = x4 + x5;
    x0 = x1 * x1;
    x2 = x2 + x0;
    x0 = x4 * x4;
    game_guest_push32(cpu->ecx);
    x2 = x2 + x0;
    game_guest_write_f32(AT(0x6c), x4);
    game_guest_write_f32(AT(0x50), x1);
    game_guest_write_f32(AT(0x00), x2);
    length = call_st0(0x00053b93u, GAME_FN_FAST_SQRT);
    game_guest_write_f32(AT(0x24), (float)length);
    x1 = 0.00001f;
    cpu->esp += 4u;
    if (!((double)0.00001f > length)) x1 = game_guest_read_f32(AT(0x20));

    x0 = game_guest_read_f32(ITEM(0x34)) + game_guest_read_f32(cpu->edi);
    if (!(x0 > x1)) return;
    x2 = game_guest_read_f32(AT(0x1c));
    x0 = x0 - x1;
    x0 = x0 / x1;
    x1 = game_guest_read_f32(AT(0x68)) * x0;
    x2 = x2 - x1;
    x1 = game_guest_read_f32(AT(0x4c)) * x0;
    game_guest_write_f32(AT(0x1c), x2);
    x2 = game_guest_read_f32(AT(0x24)) - x1;
    x1 = game_guest_read_f32(AT(0x14)) * x0;
    x0 = game_guest_read_f32(AT(0x18)) - x1;
    game_guest_write_f32(AT(0x24), x2);
    game_guest_write_f32(AT(0x18), x0);
}

/* 0x53c48: rotates by the spin at ESI + offset unless it is zero. */
static void item_spin(uint32_t offset, uint32_t rotate, uint32_t return_address)
{
    float angle;

    cpu->ecx = game_guest_read_u32(cpu->esi + offset);
    angle = (float)(int32_t)cpu->ecx;
    cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(angle, 0.0f));
    if (angle == 0.0f) return;
    game_guest_push32(cpu->ecx);
    game_call_pushed(return_address, rotate);
    cpu->esp += 4u;
}

/* 0x53da5: reflects the horizontal velocity off a wall whose normal angle
   sits at 0x48, then moves the item out to its radius from the wall. */
static void item_wall_bounce(void)
{
    float x0, x1;
    double value, sine;

    x0 = 0.0f - game_guest_read_f32(ITEM(0x50));
    cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(x0, 0.0f));
    x1 = 0.0f - game_guest_read_f32(ITEM(0x58));
    game_guest_write_f32(AT(0x20), x0);
    game_guest_write_f32(AT(0x10), x1);
    if (x0 == 0.0f) cpu->eax = game_set_ah(cpu->eax, game_ucomiss_ah(x1, 0.0f));
    if (!(x0 == 0.0f) || !(x1 == 0.0f)) {
        cpu->edx = game_guest_read_u32(AT(0x10));
        cpu->eax = game_guest_read_u32(AT(0x20));
        game_guest_push32(cpu->edx);
        game_guest_push32(cpu->eax);
        game_call_pushed(0x00053de9u, GAME_FN_ATAN2_U16);
        cpu->edi = (game_guest_read_u32(AT(0x50)) - cpu->eax) << 1;
        game_guest_push32(cpu->edi);
        value = call_fmul(0x00053df7u, GAME_FN_COS_U16, AT(0x1c));
        game_guest_push32(cpu->edi);
        game_guest_write_f32(AT(0x24), (float)value);
        value = call_fmul(0x00053e05u, GAME_FN_SIN_U16, AT(0x30));
        game_guest_push32(cpu->edi);
        value = game_x87_round((double)game_guest_read_f32(AT(0x28)) - value);
        game_guest_write_f32(ITEM(0x58), (float)value);
        value = call_fmul(0x00053e16u, GAME_FN_SIN_U16, AT(0x24));
        game_guest_push32(cpu->edi);
        game_guest_write_f32(AT(0x2c), (float)value);
        value = call_fmul(0x00053e24u, GAME_FN_COS_U16, AT(0x38));
        cpu->esp += 0x18u;
        value = game_x87_round(value + (double)game_guest_read_f32(AT(0x14)));
        game_guest_write_f32(ITEM(0x50), (float)value);
        game_guest_write_f32(ITEM(0x50), approach_zero(game_guest_read_f32(ITEM(0x50)), 0.03f));
        game_guest_write_f32(ITEM(0x54), approach_zero(game_guest_read_f32(ITEM(0x54)), 0.03f));
        game_guest_write_f32(ITEM(0x58), approach_zero(game_guest_read_f32(ITEM(0x58)), 0.03f));
    }

    /* 0x53ea9 */
    cpu->ecx = game_guest_read_u32(AT(0x48));
    game_guest_push32(cpu->ecx);
    sine = call_st0(0x00053eb3u, GAME_FN_SIN_U16);
    value = game_x87_round((double)game_guest_read_f32(ITEM(0x34)) - game_guest_read_f32(AT(0x48)));
    cpu->edx = game_guest_read_u32(AT(0x4c));
    game_guest_push32(cpu->edx);
    value = game_x87_round(sine * value);
    value = game_x87_round(value + (double)game_guest_read_f32(AT(0x24)));
    game_guest_write_f32(AT(0x24), (float)value);
    sine = call_st0(0x00053eceu, GAME_FN_COS_U16);
    value = (double)game_guest_read_f32(ITEM(0x34));
    cpu->edi = game_guest_read_u32(AT(0x24));
    value = game_x87_round(value - (double)game_guest_read_f32(AT(0x4c)));
    cpu->esp += 8u;
    value = game_x87_round(sine * value);
    value = game_x87_round(value + (double)game_guest_read_f32(AT(0x18)));
    game_guest_write_f32(AT(0x18), (float)value);
    cpu->ebx = game_guest_read_u32(AT(0x18));
}

/* Turns the surface direction at 0x30 into item space (calls returning to
   0x54250 / 0x5425b and 0x54567 / 0x54572), then |direction.y| * gain, at
   least 1e-4, into 0x10. */
static void item_tilt_gain(float gain, uint32_t return_inverse)
{
    float y;
    float x0 = 0.0f;

    cpu->ecx = AT(0x80);
    game_call_pushed(return_inverse, GAME_FN_MATRIX_LOAD_RIGID_INVERSE);
    cpu->edx = AT(0x30);
    cpu->ecx = cpu->edx;
    game_call_pushed(return_inverse + 0x0bu, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO);
    y = game_guest_read_f32(AT(0x54));
    x0 = y > x0 ? y : x0 - y;
    x0 = x0 * gain;
    game_guest_write_f32(AT(0x10), x0);
    if (0.0001f > x0) game_guest_write_f32(AT(0x10), 0.0001f);
}

/* An atan2 angle wrapped to (-0x8000, 0x8000]. */
static uint32_t wrap_angle(uint32_t angle)
{
    angle &= 0xffffu;
    if ((int32_t)angle > 0x8000) angle -= 0x10000u;
    return angle;
}

/* 0x54293-0x54324 / 0x545aa-0x5463b: steers the z spin toward the surface
   direction at 0x30 and returns the pitch angle for the x spin in EAX. */
static void item_tilt(float gain, uint32_t return_yaw, uint32_t return_sqrt,
    uint32_t return_pitch)
{
    float x0, x1, x2;

    cpu->ecx = game_guest_read_u32(AT(0x30));
    cpu->edx = game_guest_read_u32(AT(0x34));
    game_guest_push32(cpu->ecx);
    game_guest_push32(cpu->edx);
    game_call_pushed(return_yaw, GAME_FN_ATAN2_U16);
    cpu->eax = wrap_angle(cpu->eax + 0x4000u);
    cpu->esp += 8u;
    x1 = (float)(int32_t)game_guest_read_u32(ITEM(0x20));
    x0 = (float)(int32_t)cpu->eax;
    x0 = x0 * game_guest_read_f32(AT(0x10));
    x0 = x0 + x1;
    x0 = x0 * gain;
    cpu->eax = (uint32_t)game_cvttss2si(x0);
    x0 = game_guest_read_f32(AT(0x34));
    x1 = x0 * x0;
    x0 = game_guest_read_f32(AT(0x30));
    x2 = x0 * x0;
    game_guest_push32(cpu->ecx);
    x1 = x1 + x2;
    game_guest_write_u32(ITEM(0x20), cpu->eax);
    game_guest_write_f32(AT(0x00), x1);
    game_guest_write_f32(AT(0x00), (float)call_st0(return_sqrt, GAME_FN_FAST_SQRT));
    cpu->ecx = game_guest_read_u32(AT(0x3c));
    game_guest_push32(cpu->ecx);
    game_call_pushed(return_pitch, GAME_FN_ATAN2_U16);
    cpu->eax = wrap_angle(0u - cpu->eax);
    cpu->esp += 8u;
}

/* The x spin the pitch in EAX steers toward. */
static float item_pitch_spin(float gain)
{
    const float spin = (float)(int32_t)game_guest_read_u32(ITEM(0x18));
    float x0 = (float)(int32_t)cpu->eax;

    x0 = x0 * game_guest_read_f32(AT(0x10));
    x0 = x0 + spin;
    return x0 * gain;
}

/* 0x4b810(x, z): stage height four times around the item, two differences
   into 0x30 and 0x38 and the radius (negated when falling) into 0x34. EBX
   holds z and EDI x from 0x53d27 onward. */
static void item_ground_slope(float half, bool rising)
{
    float x0;
    double difference;

    game_guest_push32(cpu->ebx);
    game_guest_push32(cpu->ecx);
    x0 = rising ? game_guest_read_f32(AT(0x24)) - half : half + game_guest_read_f32(AT(0x24));
    game_guest_write_f32(AT(0x00), x0);
    difference = call_st0(rising ? 0x000541ceu : 0x00054143u, FN_STAGE_HEIGHT_AT);
    game_guest_write_f32(AT(0x1c), (float)difference);
    x0 = rising ? game_guest_read_f32(AT(0x18)) + game_guest_read_f32(AT(0x24))
        : game_guest_read_f32(AT(0x24)) - game_guest_read_f32(AT(0x18));
    cpu->esp += 8u;
    game_guest_push32(cpu->ebx);
    game_guest_push32(cpu->ecx);
    game_guest_write_f32(AT(0x00), x0);
    difference = call_st0(rising ? 0x000541edu : 0x00054162u, FN_STAGE_HEIGHT_AT);
    difference = game_x87_round((double)game_guest_read_f32(AT(0x1c)) - difference);
    if (rising) {
        game_guest_write_u32(AT(0x3c), game_guest_read_u32(AT(0x48)));
    } else {
        game_guest_write_f32(AT(0x3c), 0.0f - game_guest_read_f32(AT(0x48)));
    }
    game_guest_write_f32(AT(0x38), (float)difference);
    /* After the 4-byte cleanup the original stores z before pushing x. */
    x0 = rising ? game_guest_read_f32(AT(0x20)) - game_guest_read_f32(AT(0x18))
        : game_guest_read_f32(AT(0x18)) + game_guest_read_f32(AT(0x20));
    cpu->esp += 4u;
    game_guest_write_f32(AT(0x00), x0);
    game_guest_push32(cpu->edi);
    difference = call_st0(rising ? 0x0005421bu : 0x00054193u, FN_STAGE_HEIGHT_AT);
    game_guest_write_f32(AT(0x1c), (float)difference);
    x0 = rising ? game_guest_read_f32(AT(0x18)) + game_guest_read_f32(AT(0x20))
        : game_guest_read_f32(AT(0x20)) - game_guest_read_f32(AT(0x18));
    cpu->esp += 4u;
    game_guest_write_f32(AT(0x00), x0);
    game_guest_push32(cpu->edi);
    difference = call_st0(rising ? 0x00054239u : 0x000541b1u, FN_STAGE_HEIGHT_AT);
    difference = game_x87_round((double)game_guest_read_f32(AT(0x1c)) - difference);
    cpu->esp += 8u;
    game_guest_write_f32(AT(0x38), (float)difference);
}

/* 0x54076: the item reached the ground: bounce it, damp the spin, settle it
   along the slope. `ground` is the stage height, `feet` y minus the
   clearance at 0x2c. */
static void item_ground_bounce(float ground, float feet, float clearance)
{
    float x0, x1, x2, x3, x6;
    bool rising;

    game_guest_write_f32(ITEM(0x50), approach_zero(game_guest_read_f32(ITEM(0x50)), 0.01f));
    x0 = approach_zero(game_guest_read_f32(ITEM(0x58)), 0.01f);
    rising = !(0.0f > game_guest_read_f32(AT(0x54)));
    game_guest_write_f32(ITEM(0x58), x0);
    x0 = game_guest_read_f32(ITEM(0x30)) * game_guest_read_f32(ITEM(0x54));
    x6 = 0.0f - x0;
    x0 = ground - feet;
    x0 = x0 * game_guest_read_f32(ITEM(0x30));
    x0 = x0 + ground;
    x0 = x0 + clearance;
    game_guest_write_f32(AT(0x24), x0);
    x0 = (float)(int32_t)game_guest_read_u32(ITEM(0x1c));
    x0 = x0 * 0.01f;
    cpu->eax = (uint32_t)game_cvttss2si(x0);
    x0 = game_guest_read_f32(ITEM(0x34));
    game_guest_write_f32(AT(0x40), x0);
    x0 = x0 * 0.5f;
    game_guest_write_f32(ITEM(0x54), x6);
    game_guest_write_u32(ITEM(0x1c), cpu->eax);
    game_guest_write_f32(AT(0x10), x0);
    item_ground_slope(x0, rising);

    item_tilt_gain(0.5f, 0x00054250u);
    item_tilt(0.5f, 0x000542a2u, 0x00054306u, 0x00054313u);

    x0 = item_pitch_spin(0.5f);
    x3 = game_guest_read_f32(AT(0x24)) - game_guest_read_f32(AT(0x2c));
    x1 = game_guest_read_f32(AT(0x28));
    cpu->edx = (uint32_t)game_cvttss2si(x0);
    x0 = game_guest_read_f32(ITEM(0x54)) - game_guest_read_f32(ITEM(0x2c));
    game_guest_write_u32(ITEM(0x18), cpu->edx);
    game_guest_write_f32(ITEM(0x54), x0);
    if (x1 >= x3) {
        /* Still under the rest height: push it back up, slowed. */
        game_guest_write_f32(ITEM(0x50), approach_zero(game_guest_read_f32(ITEM(0x50)), 0.01f));
        game_guest_write_f32(ITEM(0x58), approach_zero(game_guest_read_f32(ITEM(0x58)), 0.01f));
        x2 = game_guest_read_f32(ITEM(0x2c));
        x1 = x1 - x3;
        x3 = x1 / game_guest_read_f32(ITEM(0x38));
        x1 = x1 * 0.05f;
        x2 = x2 * x3;
        x2 = x2 * 2.0f;
        x2 = x2 + game_guest_read_f32(ITEM(0x54));
        game_guest_write_f32(ITEM(0x54), x2);
        game_guest_write_f32(ITEM(0x54), approach_zero(x2, x1));
        x3 = x3 * 0.0f;
        x0 = x3 + game_guest_read_f32(ITEM(0x50));
        x3 = x3 + game_guest_read_f32(ITEM(0x58));
        game_guest_write_f32(ITEM(0x50), x0);
        game_guest_write_f32(ITEM(0x58), x3);
    }
    if (game_guest_read_u8(ITEM(1)) == 5u) game_guest_write_u8(ITEM(1), 2u);
}

/* 0x5445b: above the stage but below the rest height: lift it gently, stop
   it and lay it flat along the ground. */
static void item_ground_settle(float rest, float feet)
{
    float x0;
    bool rising;

    game_guest_write_f32(ITEM(0x50), approach_zero(game_guest_read_f32(ITEM(0x50)), 0.02f));
    game_guest_write_f32(ITEM(0x58), approach_zero(game_guest_read_f32(ITEM(0x58)), 0.02f));
    x0 = rest - feet;
    x0 = x0 / game_guest_read_f32(ITEM(0x38));
    x0 = x0 * game_guest_read_f32(ITEM(0x2c));
    x0 = x0 * 2.0f;
    x0 = x0 - game_guest_read_f32(ITEM(0x2c));
    if (-0.0001f > x0) {
        x0 = -0.0001f;
    } else if (x0 > 0.0001f) {
        x0 = 0.0001f;
    }
    x0 = x0 + game_guest_read_f32(ITEM(0x54));
    game_guest_write_f32(ITEM(0x54), x0);
    if (-0.001f > x0) {
        x0 = -0.001f;
    } else if (x0 > 0.001f) {
        x0 = 0.001f;
    }
    rising = !(0.0f > game_guest_read_f32(AT(0x54)));
    game_guest_write_f32(ITEM(0x54), x0);
    x0 = (float)(int32_t)game_guest_read_u32(ITEM(0x1c));
    x0 = x0 * 0.2f;
    cpu->eax = (uint32_t)game_cvttss2si(x0);
    game_guest_write_f32(ITEM(0x50), 0.0f);
    game_guest_write_f32(ITEM(0x58), 0.0f);
    game_guest_write_u32(ITEM(0x1c), cpu->eax);
    game_guest_write_f32(AT(0x38), 0.0f);
    game_guest_write_f32(AT(0x30), 0.0f);
    if (rising) {
        game_guest_write_u32(AT(0x34), game_guest_read_u32(ITEM(0x34)));
    } else {
        game_guest_write_f32(AT(0x34), 0.0f - game_guest_read_f32(ITEM(0x34)));
    }
    item_tilt_gain(0.05f, 0x00054567u);
    item_tilt(0.85f, 0x000545b9u, 0x0005461du, 0x0005462au);
    cpu->edx = (uint32_t)game_cvttss2si(item_pitch_spin(0.85f));
    game_guest_write_u32(ITEM(0x18), cpu->edx);
}

/* 0x53a12-0x53f89: one flight step, ending with the new position written
   into the item matrix at 0xb0. */
static void item_flight_step(void)
{
    float x0, x1, x2, x3, x4, x5;
    double value;

    game_guest_write_f32(AT(0x1c), game_guest_read_f32(AT(0xb0)) + game_guest_read_f32(ITEM(0x50)));
    game_guest_write_f32(AT(0x24), game_guest_read_f32(AT(0xb4)) + game_guest_read_f32(ITEM(0x54)));
    game_guest_write_f32(AT(0x18), game_guest_read_f32(AT(0xb8)) + game_guest_read_f32(ITEM(0x58)));
    cpu->ebx = GAME_GUEST_FIGHTER_BONE_SPHERES;
    do {
        cpu->edi = ITEM_CAPSULES;
        game_guest_write_u32(AT(0x2c), 5u);
        do {
            item_capsule_push();
            cpu->eax = game_guest_read_u32(AT(0x2c));
            cpu->edi += 8u;
            cpu->eax -= 1u;
            game_guest_write_u32(AT(0x2c), cpu->eax);
        } while (cpu->eax != 0u);
        cpu->ebx += 0x200u;
    } while ((int32_t)cpu->ebx < (int32_t)GAME_GUEST_FIGHTER_BONE_SPHERES_END);

    /* Spin the item matrix, then find its down axis. */
    cpu->ecx = AT(0x80);
    game_call_pushed(0x00053c48u, GAME_FN_MATRIX_LOAD);
    item_spin(0x20u, GAME_FN_MATRIX_ROTATE_Z, 0x00053c62u);
    item_spin(0x1cu, GAME_FN_MATRIX_ROTATE_Y, 0x00053c7fu);
    item_spin(0x18u, GAME_FN_MATRIX_ROTATE_X, 0x00053c9cu);
    cpu->ecx = AT(0x80);
    game_call_pushed(0x00053cabu, GAME_FN_MATRIX_STORE);
    cpu->edx = AT(0x50);
    cpu->ecx = cpu->edx;
    game_guest_write_f32(AT(0x50), 0.0f);
    game_guest_write_f32(AT(0x54), -1.0f);
    game_guest_write_f32(AT(0x58), 0.0f);
    game_call_pushed(0x00053cd3u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO);
    x0 = game_guest_read_f32(AT(0x58));
    x1 = x0 * x0;
    x0 = game_guest_read_f32(AT(0x50));
    x2 = x0 * x0;
    game_guest_push32(cpu->ecx);
    x1 = x1 + x2;
    game_guest_write_f32(AT(0x00), x1);
    value = call_fmul(0x00053cfcu, GAME_FN_FAST_SQRT, ITEM(0x34));
    x0 = game_guest_read_f32(AT(0x58));
    cpu->esp += 4u;
    game_guest_write_f32(AT(0x2c), (float)value);
    if (x0 >= 0.0f) {
        x0 = game_guest_read_f32(ITEM(0x38));
        if (x0 > game_guest_read_f32(AT(0x2c))) game_guest_write_f32(AT(0x2c), x0);
    }

    /* 0x53d27: what the stage has at the item. */
    cpu->ebx = game_guest_read_u32(AT(0x18));
    cpu->edi = game_guest_read_u32(AT(0x1c));
    game_guest_push32(cpu->ebx);
    game_guest_push32(cpu->edi);
    cpu->ecx = AT(0x4c);
    game_guest_push32(cpu->ecx);
    cpu->edx = AT(0x54);
    game_guest_push32(cpu->edx);
    game_guest_push32(0u);
    game_call_pushed(0x00053d42u, 0x00146230u);
    cpu->esp += 0x14u;
    if (cpu->eax == 0x16u) {
        if (0.0f > game_guest_read_f32(AT(0x44))) game_guest_write_u32(AT(0x40), 1u);
    } else if (cpu->eax == 0x21u) {
        cpu->eax = game_guest_read_u8(ITEM(8));
        game_guest_push32(cpu->eax);
        game_guest_push32(cpu->ebx);
        game_guest_push32(cpu->edi);
        game_call_pushed(0x00053d77u, 0x00145080u);
        cpu->ecx = game_set_low8(cpu->ecx, game_guest_read_u8(STAGE_SNAPSHOT));
        cpu->esp += 0x0cu;
        game_guest_write_u32(AT(0x60), cpu->eax);
        game_guest_write_u8(ITEM(8), (uint8_t)cpu->ecx);
    } else if ((int32_t)cpu->eax >= 0x0f
        && game_guest_read_f32(ITEM(0x34)) > game_guest_read_f32(AT(0x44))) {
        item_wall_bounce();
    }

    /* 0x53eea: ground height under the item's lowest point. */
    value = game_x87_round((double)game_guest_read_f32(AT(0x58)) * game_guest_read_f32(ITEM(0x34)));
    value = game_x87_round((double)game_guest_read_f32(AT(0x18)) - value);
    game_guest_write_f32(AT(0x14), (float)value);
    value = (double)game_guest_read_f32(AT(0x50));
    cpu->eax = game_guest_read_u32(AT(0x14));
    value = game_x87_round(value * (double)game_guest_read_f32(ITEM(0x34)));
    game_guest_push32(cpu->eax);
    value = game_x87_round((double)game_guest_read_f32(AT(0x20)) - value);
    game_guest_write_f32(AT(0x50), (float)value);
    cpu->ecx = game_guest_read_u32(AT(0x50));
    game_guest_push32(cpu->ecx);
    game_guest_push32(GAME_GUEST_STAGE_GROUND);
    game_guest_write_f32(AT(0x2c), (float)call_st0(0x00053f1cu, GAME_FN_GROUND_HEIGHT));
    cpu->edx = game_guest_read_u32(AT(0x34));
    game_guest_push32(cpu->edx);
    game_guest_write_f32(AT(0x38), (float)call_st0(0x00053f2au, 0x0004dc40u));
    cpu->eax = game_guest_read_u32(AT(0x50));
    cpu->esp += 0x10u;

    if (cpu->eax != 0u) {
        /* Over a pit: fall, and rest once well below the ground. */
        x0 = game_guest_read_f32(AT(0x20)) - 3.0f;
        if (x0 > game_guest_read_f32(AT(0x24))) game_guest_write_u8(ITEM(1), 0u);
        goto fall;
    }
    x4 = game_guest_read_f32(AT(0x24));
    x5 = game_guest_read_f32(AT(0x2c));
    x3 = game_guest_read_f32(AT(0x20));
    x4 = x4 - x5;
    if (x3 >= x4) {
        item_ground_bounce(x3, x4, x5);
        goto store;
    }
    x0 = game_guest_read_f32(AT(0x28));
    if (!(x0 >= x4)) goto fall;
    item_ground_settle(x0, x4);
    goto store;

fall:
    game_guest_sub_f32(ITEM(0x54), ITEM(0x54), ITEM(0x2c));
store:
    game_guest_write_u32(AT(0xb0), game_guest_read_u32(AT(0x1c)));
    game_guest_write_u32(AT(0xb4), game_guest_read_u32(AT(0x24)));
    game_guest_write_u32(AT(0xb8), game_guest_read_u32(AT(0x18)));
}

/* 0x539e8: states 2 and 5, flying. */
static void item_state_flying(uint32_t frame_pointer)
{
    cpu->eax = game_guest_read_u8(frame_pointer + 0x0cu);
    game_guest_write_u8(cpu->eax + ITEM_AIRBORNE, 1u);
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    if ((cpu->eax & 0xffu) == 0u) {
        cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(ITEM_RESET_FLAG));
        if ((cpu->eax & 0xffu) != 0u) {
            game_guest_write_u8(ITEM(1), 0u);
            return;
        }
        item_flight_step();
    }

    /* 0x53f92 */
    cpu->ecx = AT(0x80);
    game_call_pushed(0x00053f9eu, GAME_FN_MATRIX_LOAD);
    if (game_guest_read_u8(ITEM(1)) == 5u) {
        /* A thrown item that leaves the view comes to rest. */
        cpu->ecx = 0u;
        game_call_pushed(0x00053fabu, GAME_FN_MATRIX_PUSH);
        cpu->ecx = game_guest_read_u32(AT(0x64)) + 0x80u;
        game_call_pushed(0x00053fbau, 0x00286790u);
        if (cpu->eax == 0u) game_guest_write_u8(ITEM(1), (uint8_t)cpu->eax);
        cpu->ecx = 1u;
        game_call_pushed(0x00053fcbu, GAME_FN_MATRIX_POP);
    }
    cpu->eax = game_guest_read_u32(AT(0x60));
    if (cpu->eax != 0u) game_call_pushed(0x00053fd8u, 0x00144890u);
}

/* 0x54667: state 4, snatched: ride the snatcher's hand, then fly off. */
static void item_state_snatched(uint32_t frame_pointer)
{
    cpu->ebx = game_guest_read_u8(frame_pointer + 0x0cu);
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    game_guest_write_u8(cpu->ebx + ITEM_AIRBORNE, 0u);
    if ((cpu->eax & 0xffu) != 0u) {
        cpu->ecx = AT(0x80);
        game_call_pushed(0x000547a1u, GAME_FN_MATRIX_LOAD);
        return;
    }
    if (game_guest_read_u8(cpu->edi + 0x37u) == 0x0du) {
        cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(cpu->edi + 0x3eu));
        cpu->ecx = game_bone_matrix_select((cpu->eax & 0xffu) != 0u ? 5u : 11u, false, NULL);
        game_call_pushed(0x000546cau, GAME_FN_MATRIX_LOAD);
        cpu->ecx = (cpu->ebx << 6) + 0x0080b6a0u;
        game_call_pushed(0x000546dau, GAME_FN_MATRIX_PREMULTIPLY);
        cpu->edx = game_guest_read_u32(AT(0x10));
        cpu->eax = game_guest_read_u16(cpu->edx * 2u + FIGHTER_MOVE_FRAME) - 1u;
        if ((int32_t)cpu->eax >= 0x28) {
            float velocity;

            cpu->ecx = game_set_low8(cpu->ecx, game_guest_read_u8(AT(0x28)));
            velocity = (game_guest_read_f32(AT(0xb0)) - game_guest_read_f32(ITEM(0x60))) * 0.5f;
            game_guest_write_u8(ITEM(7), (uint8_t)cpu->ecx);
            cpu->edx = game_set_low8(cpu->edx, game_guest_read_u8(STAGE_SNAPSHOT));
            game_guest_write_f32(ITEM(0x50), velocity);
            velocity = (game_guest_read_f32(AT(0xb4)) - game_guest_read_f32(ITEM(0x64))) * 0.5f;
            game_guest_write_f32(ITEM(0x54), velocity);
            velocity = (game_guest_read_f32(AT(0xb8)) - game_guest_read_f32(ITEM(0x68))) * 0.5f;
            game_guest_write_u8(ITEM(8), (uint8_t)cpu->edx);
            game_guest_write_u8(ITEM(1), 5u);
            game_guest_write_f32(ITEM(0x58), velocity);
            game_guest_write_u32(ITEM(0x18), 0x38eu);
            game_guest_write_u32(ITEM(0x1c), 0x71cu);
            game_guest_write_u32(ITEM(0x20), 0x16cu);
        }
    } else {
        cpu->ecx = AT(0x80);
        game_call_pushed(0x00054691u, GAME_FN_MATRIX_LOAD);
        cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(AT(0x28)));
        game_guest_write_u8(ITEM(7), (uint8_t)cpu->eax);
        cpu->ecx = game_set_low8(cpu->ecx, game_guest_read_u8(STAGE_SNAPSHOT));
        game_guest_write_u8(ITEM(8), (uint8_t)cpu->ecx);
        game_guest_write_u8(ITEM(1), 2u);
    }
    /* 0x54766 */
    game_guest_write_u32(ITEM(0x60), game_guest_read_u32(AT(0xb0)));
    game_guest_write_u32(ITEM(0x64), game_guest_read_u32(AT(0xb4)));
    game_guest_write_u32(ITEM(0x68), game_guest_read_u32(AT(0xb8)));
}

/* 0x547a6: state 6, picked up: carried in the hand, held after frame 93. */
static void item_state_picked_up(void)
{
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(cpu->edi + 0x3eu));
    cpu->ecx = game_guest_read_u32(GAME_GUEST_BONE_FORWARD_PALETTE_PTR);
    if ((cpu->eax & 0xffu) != 0u) {
        cpu->ecx += 0x2c0u;
        game_call_pushed(0x000547beu, GAME_FN_MATRIX_LOAD);
        cpu->ecx = 0x0064c050u;
    } else {
        cpu->ecx += 0x140u;
        game_call_pushed(0x000547d0u, GAME_FN_MATRIX_LOAD);
        cpu->ecx = 0x0064c090u;
    }
    game_call_pushed(0x000547dau, GAME_FN_MATRIX_PREMULTIPLY);
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    if ((cpu->eax & 0xffu) != 0u) return;
    cpu->eax = game_guest_read_u32(AT(0x10));
    cpu->ecx = game_guest_read_u16(cpu->eax * 2u + FIGHTER_MOVE_FRAME) - 1u;
    if ((int32_t)cpu->ecx < 0x5d) return;
    game_guest_write_u8(ITEM(1), 1u);
}

/* 0x53fd8: draws a visible item and records its world rotation. */
static void item_draw(void)
{
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(ITEM(1)));
    if ((cpu->eax & 0xffu) == 0u) return;
    cpu->eax = game_set_low8(cpu->eax, game_guest_read_u8(ITEM(3)));
    if ((cpu->eax & 0xffu) != 0u) game_call_pushed(0x00053febu, 0x0004ba10u);
    cpu->ecx = game_guest_read_u32(GAME_GUEST_FIGHTER_RENDER_OPTIONS) >> 15;
    cpu->ecx = game_set_low8(cpu->ecx, ~cpu->ecx);
    if ((cpu->ecx & 1u) == 0u) return;
    cpu->ecx = AT(0x80);
    game_call_pushed(0x00054007u, GAME_FN_MATRIX_STORE);
    cpu->edx = AT(0xc4);
    cpu->ecx = AT(0x80);
    game_call_pushed(0x0005401au, 0x00285760u);
    cpu->ecx = game_set_low16(cpu->ecx, game_guest_read_u16(AT(0xcc)));
    cpu->edx = game_set_low16(cpu->edx, game_guest_read_u16(AT(0xc4)));
    cpu->eax = game_set_low16(cpu->eax, game_guest_read_u16(AT(0xc8)));
    game_guest_write_u16(ITEM(0x16), (uint16_t)cpu->ecx);
    cpu->ecx = game_guest_read_u32(AT(0x6c));
    game_guest_write_u16(ITEM(0x12), (uint16_t)cpu->edx);
    game_guest_write_u16(ITEM(0x14), (uint16_t)cpu->eax);
    game_call_pushed(0x00054047u, GAME_FN_MATRIX_GET_TRANSLATION);
    cpu->ecx = game_guest_read_u32(AT(0x64));
    game_call_pushed(0x00054050u, GAME_FN_MODEL_DRAW);
}

static void item_update(uint32_t frame_pointer)
{
    uint32_t state;

    cpu->ebx = game_set_low8(cpu->ebx, game_guest_read_u8(frame_pointer + 8u));
    cpu->edi = cpu->ebx & 0xffu;
    game_guest_write_u32(AT(0x10), cpu->edi);
    cpu->edi = cpu->edi * 0x94u + FIGHTER_STATE;
    game_call_pushed(0x000536beu, GAME_FN_MATRIX_LOAD_IDENTITY);
    cpu->ecx = ITEM(0x70);
    game_guest_write_u32(AT(0x6c), cpu->ecx);
    game_call_pushed(0x000536cau, GAME_FN_MATRIX_TRANSLATE_VEC3);
    rotate_zyx(ITEM(0x16), ITEM(0x14), ITEM(0x12), 0x000536d4u);
    cpu->ecx = AT(0x80);
    game_call_pushed(0x000536f7u, GAME_FN_MATRIX_STORE);
    cpu->eax = game_guest_read_u16(ITEM(0x0a));
    cpu->ecx = game_guest_read_u32(GAME_GUEST_FIGHTER_OBJECTS);
    cpu->edx = game_guest_read_u32(cpu->ecx + cpu->eax * 4u);
    cpu->eax = game_guest_read_u8(GAME_GUEST_STAGE_SLOT);
    cpu->ecx = game_set_low8(cpu->ecx, game_guest_read_u8(cpu->eax + GAME_GUEST_STAGE_IDS));
    state = game_guest_read_u8(ITEM(1));
    cpu->eax = state;
    game_guest_write_u32(AT(0x64), cpu->edx);
    game_guest_write_u8(AT(0x28), (uint8_t)cpu->ecx);
    game_guest_write_u32(AT(0x40), 0u);
    switch (state) {
    case 0u: item_state_resting(); break;
    case 1u: item_state_held(frame_pointer); break;
    case 2u:
    case 5u: item_state_flying(frame_pointer); break;
    case 4u: item_state_snatched(frame_pointer); break;
    case 6u: item_state_picked_up(); break;
    default: break;
    }
    item_draw();
}

static void fighter_accessory_item_update(void)
{
    const uint32_t entry = cpu->esp;
    const uint32_t frame_pointer = entry - 4u;

    /* PUSH EBP; MOV EBP,ESP; AND ESP,-16; SUB ESP,0xc4; PUSH EBX, ESI, EDI */
    game_guest_write_u32(frame_pointer, cpu->ebp);
    cpu->ebp = frame_pointer;
    cpu->esp = (frame_pointer & 0xfffffff0u) - 0xc4u;
    game_guest_push32(cpu->ebx);
    game_guest_push32(cpu->esi);
    cpu->esi = game_guest_read_u32(frame_pointer + 0x10u);
    game_guest_push32(cpu->edi);
    game_guest_write_u32(AT(0x60), 0u);
    if (game_guest_read_u8(cpu->esi) != 3u) item_update(frame_pointer);
    /* POP EDI, ESI, EBX; MOV ESP,EBP; POP EBP; RET */
    cpu->edi = game_guest_pop32();
    cpu->esi = game_guest_pop32();
    cpu->ebx = game_guest_pop32();
    cpu->esp = cpu->ebp;
    cpu->ebp = game_guest_pop32();
    cpu->esp += 4u;
}

RecompFunction recomp_fighter_accessory_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00053680u: return fighter_accessory_item_update;
    default: return NULL;
    }
}
