/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter cloth grid simulation, 0x57550-0x58112.

   0x57550 (fighter_cloth_grid_update) simulates a fighter's 0x7c-byte cloth
   grid records. Its distance passes (0x4ed80) live in game_fighter_rope.c
   and its collisions (0x4f9a0, 0x4fb80) in game_cloth_collide.c.

   Rollback SyncTest hashes guest RAM, and every callee spills the registers
   it saves below the stack pointer, where later code reads the leftover
   bytes. So this body is a register-level transliteration of the original:
   it keeps EAX..EBP and ESP in recomp_runtime.registers exactly as the
   original instructions leave them, rebuilds the same aligned frame, pushes
   the same words (the CALL return addresses included) and reaches every
   callee through kernel_call_guest_at. Scalar SSE work keeps the original
   operand order, one IEEE single operation per instruction; packed moves
   keep all four lanes. The x87 values the callees return are popped as the
   original FSTP/FCOMIP sequences do. XMM registers are not written back:
   every caller treats them as volatile.

   A cloth node is 0x40 bytes: position at +0x00 (four lanes), velocity at
   +0x20..+0x28, previous position at +0x30. A velocity x of 900.0 or more
   pins the node; 901.0 makes it follow bone byte +0x24 at the local point
   +0x28 points at, 902.0 copies that point verbatim, 900.0 freezes it. */
#include "game_decomp_abi.h"

/* .rdata constants: 900/901/902 at 0x3c2e60/58/5c, 0.5 at 0x3c1a40, 1.0 at
   0x3c1a44, 0.002 at 0x3c2e68 and 0.001 at 0x3c2d84. */
#define CLOTH_PIN_FROZEN 900.0f
#define CLOTH_PIN_BONE 901.0f
#define CLOTH_PIN_COPY 902.0f
#define CLOTH_HALF 0.5f
#define CLOTH_GRID_FLOOR_BIAS 0.002f
#define CLOTH_GRID_FLOOR_STEP 0.001f

/* 0x5772e: one free node of 0x57550's integration loop. EBX is the node,
   ESI node+0x24, EDI the record; x4/x5 are the halved damping (+0x1c) and
   gravity (+0x14). The velocity lands at frame+0x60 before it is damped by
   record+0x18, then the velocity is halved by x4, pulled down by x5, pushed
   by g_fighter_vertex_offset and added to the position. */
static void grid_integrate_node(uint32_t frame, float x4, float x5)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    float damp, dx, dy, dz;

    r->ecx = frame + 0x60u;
    game_guest_vec4_op(r->ecx, r->ebx, r->esi + 0x0cu, true);
    damp = game_guest_read_f32(r->edi + 0x18u);
    dy = game_guest_read_f32(frame + 0x64u) * damp;
    dz = game_guest_read_f32(frame + 0x68u) * damp;
    game_guest_write_f32(frame + 0x64u, dy);
    game_guest_write_f32(r->esi, dy + game_guest_read_f32(r->esi));
    game_guest_inc_f32(r->esi + 4u, dz);
    dx = damp * game_guest_read_f32(frame + 0x60u);
    game_guest_inc_f32(r->esi - 4u, dx);
    game_guest_write_f32(r->esi - 4u, game_guest_read_f32(r->esi - 4u) * x4);
    game_guest_write_f32(r->esi, x4 * game_guest_read_f32(r->esi));
    game_guest_write_f32(r->esi + 4u, game_guest_read_f32(r->esi + 4u) * x4);
    game_guest_dec_f32(r->esi, x5);
    game_guest_add_f32(r->esi - 4u, r->esi - 4u, GAME_GUEST_VERTEX_OFFSET);
    game_guest_add_f32(r->esi, GAME_GUEST_VERTEX_OFFSET + 4u, r->esi);
    game_guest_add_f32(r->esi + 4u, r->esi + 4u, GAME_GUEST_VERTEX_OFFSET + 8u);
    r->edx = r->ebx;
    r->eax = game_guest_read_u32(r->edx);
    r->ecx = game_guest_read_u32(r->edx + 4u);
    r->edx = game_guest_read_u32(r->edx + 8u);
    game_guest_write_u32(r->esi + 0x0cu, r->eax);
    game_guest_write_u32(r->esi + 0x10u, r->ecx);
    game_guest_write_u32(r->esi + 0x14u, r->edx);
    game_guest_add_f32(r->ebx, r->ebx, r->esi - 4u);
    game_guest_add_f32(r->esi - 0x20u, r->esi - 0x20u, r->esi);
    game_guest_write_f32(frame + 0x60u, dx);
    game_guest_write_f32(frame + 0x68u, dz);
    game_guest_add_f32(r->esi - 0x1cu, r->esi + 4u, r->esi - 0x1cu);
}

/* One node of an impulse entry: an unpinned node takes the impulse at
   frame+0x50, then the impulse is scaled by entry+0x18 for the next node. */
static void grid_impulse_node(uint32_t frame, uint32_t node, uint32_t entry)
{
    const float scale = game_guest_read_f32(entry + 0x18u);

    if (!(game_guest_read_f32(node + 0x20u) >= CLOTH_PIN_FROZEN)) {
        game_guest_add_f32(node, node, frame + 0x50u);
        game_guest_add_f32(node + 4u, node + 4u, frame + 0x54u);
        game_guest_add_f32(node + 8u, frame + 0x58u, node + 8u);
    }
    for (uint32_t lane = 0u; lane < 0x0cu; lane += 4u) {
        game_guest_write_f32(frame + 0x50u + lane,
            game_guest_read_f32(frame + 0x50u + lane) * scale);
    }
}

/* 0x578af: applies impulse entry ESI (u8 count at +2, node pointer at +4,
   s8 node step at +1) through the 4-way unrolled loop and its remainder,
   leaving EAX..EDX as the original does. */
static void grid_apply_impulse(uint32_t frame)
{
    RecompRegisters *const r = &recomp_runtime.registers;

    r->ecx = game_guest_read_u8(r->esi + 2u);
    r->eax = game_guest_read_u32(r->esi + 4u);
    if ((int32_t)r->ecx >= 4) {
        r->edx = ((r->ecx - 4u) >> 2) + 1u;
        r->ebx = 0u - r->edx;
        r->ecx = r->ecx + r->ebx * 4u;
        do {
            for (unsigned k = 0u; k < 4u; ++k) {
                grid_impulse_node(frame, r->eax, r->esi);
                r->ebx = (uint32_t)(int32_t)(int8_t)game_guest_read_u8(r->esi + 1u) << 6;
                r->eax += r->ebx;
            }
            --r->edx;
        } while (r->edx != 0u);
        r->ebx = game_set_low8(r->ebx, game_guest_read_u8(frame + 0x13u));
    }
    while ((int32_t)r->ecx > 0) {
        grid_impulse_node(frame, r->eax, r->esi);
        r->edx = (uint32_t)(int32_t)(int8_t)game_guest_read_u8(r->esi + 1u) << 6;
        r->eax += r->edx;
        --r->ecx;
    }
}

/* 0x57c40: the edge between first-column node EBX and last-column node ESI
   (same row j) of a closed grid (record+0 == 0), rest length at
   record+0x4c[j]. Two free nodes share the correction; a pinned one leaves
   it all to the other. */
static void grid_close_edge(uint32_t frame)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t a = r->ebx;
    const uint32_t b = r->esi;
    float wa;
    float wb;
    float dz;
    float dy;
    float dx;

    r->eax = game_guest_read_u32(r->edi + 0x4cu);
    r->ecx = game_guest_read_u32(frame + 0x18u);
    game_guest_write_u32(frame + 0x14u, game_guest_read_u32(r->eax + r->ecx * 4u));
    wa = game_guest_read_f32(a + 0x20u);
    wb = game_guest_read_f32(b + 0x20u);
    if (!(wa >= CLOTH_PIN_FROZEN)) {
        dz = game_guest_read_f32(a + 8u) - game_guest_read_f32(b + 8u);
        dy = game_guest_read_f32(a + 4u) - game_guest_read_f32(b + 4u);
        dx = game_guest_read_f32(a) - game_guest_read_f32(b);
        if (!(wb >= CLOTH_PIN_FROZEN)) {
            float x0;
            float x1;
            float x2;
            float x3;

            game_guest_write_f32(frame + 0x30u, dz);
            game_guest_write_f32(frame + 0x2cu, dy);
            game_guest_write_f32(frame + 0x28u, dx);
            if (!game_cloth_sqrt_exceeds(0x00057cccu, (dz * dz + dy * dy) + dx * dx,
                    frame + 0x1cu, frame + 0x14u)) {
                return;
            }
            x3 = game_guest_read_f32(a);
            x0 = game_cloth_pull_scale(frame + 0x1cu, frame + 0x14u) * CLOTH_HALF;
            x2 = x0 * game_guest_read_f32(frame + 0x28u);
            x3 = x3 - x2;
            game_guest_write_f32(a, x3);
            x3 = game_guest_read_f32(a + 4u);
            x1 = x0 * game_guest_read_f32(frame + 0x2cu);
            x0 = x0 * game_guest_read_f32(frame + 0x30u);
            x3 = x3 - x1;
            game_guest_write_f32(a + 4u, x3);
            x3 = game_guest_read_f32(a + 8u);
            x3 = x3 - x0;
            game_guest_write_f32(a + 8u, x3);
            x1 = x1 + game_guest_read_f32(b + 4u);
            x3 = game_guest_read_f32(b);
            game_guest_write_f32(b + 4u, x1);
            x1 = game_guest_read_f32(b + 8u);
            x3 = x3 + x2;
            game_guest_write_f32(b, x3);
            x1 = x1 + x0;
            game_guest_write_f32(b + 8u, x1);
            return;
        }
        game_guest_write_f32(frame + 0x3cu, dz);
        game_guest_write_f32(frame + 0x38u, dy);
        game_guest_write_f32(frame + 0x34u, dx);
        if (game_cloth_sqrt_exceeds(0x00057dabu, (dz * dz + dy * dy) + dx * dx,
                frame + 0x1cu, frame + 0x14u)) {
            game_cloth_pull_point(a, game_cloth_pull_scale(frame + 0x1cu, frame + 0x14u),
                frame + 0x34u, frame + 0x38u, frame + 0x3cu);
        }
        return;
    }
    if (wb >= CLOTH_PIN_FROZEN) return;
    dz = game_guest_read_f32(b + 8u) - game_guest_read_f32(a + 8u);
    dy = game_guest_read_f32(b + 4u) - game_guest_read_f32(a + 4u);
    dx = game_guest_read_f32(b) - game_guest_read_f32(a);
    game_guest_write_f32(frame + 0x48u, dz);
    game_guest_write_f32(frame + 0x44u, dy);
    game_guest_write_f32(frame + 0x40u, dx);
    if (game_cloth_sqrt_exceeds(0x00057e90u, (dz * dz + dy * dy) + dx * dx,
            frame + 0x1cu, frame + 0x14u)) {
        game_cloth_pull_point(b, game_cloth_pull_scale(frame + 0x1cu, frame + 0x14u),
            frame + 0x40u, frame + 0x44u, frame + 0x48u);
    }
}

/* 0x57f90: keeps an unpinned node at or above "height"; a node it lifts loses
   its velocity. */
static void grid_floor_node(uint32_t node, float height)
{
    if (game_guest_read_f32(node + 0x20u) >= CLOTH_PIN_FROZEN) return;
    if (!(height > game_guest_read_f32(node + 4u))) return;
    game_guest_write_f32(node + 4u, height);
    game_guest_write_f32(node + 0x28u, 0.0f);
    game_guest_write_f32(node + 0x24u, 0.0f);
    game_guest_write_f32(node + 0x20u, 0.0f);
}

/* 0x57580..0x58112: one cloth grid record, EDI. Frame slots (frame = ESP
   after the three pushes): +0x13 cached impulse bone, +0x14 rest length,
   +0x18 loop counter / floor height, +0x1c distance / column counter,
   +0x20 and +0x24 the halved damping and gravity, +0x28..+0x48 spilled edge
   offsets, +0x4c the next wind delay, +0x50 the impulse, +0x60 the velocity,
   +0x70 the record bone's translation. */
static void grid_update_record(uint32_t frame)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    float x4;
    float x5;

    if (game_guest_read_u8(r->edi + 2u) == 0x80u) {
        r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_ALT_MATRIX_DRAW));
        if ((uint8_t)r->eax == 0u) return;
    }
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->edi + 6u));
    if ((uint8_t)r->eax == 0u) return;
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->edi + 5u));
    if ((uint8_t)r->eax == 0u) return;

    game_guest_write_u32(GAME_GUEST_CLOTH_ALWAYS_PULL, 0u);
    if ((game_guest_read_u8(r->edi + 0x0cu) & 0x10u) != 0u) {
        game_guest_write_u32(GAME_GUEST_CLOTH_ALWAYS_PULL, 1u);
    }
    r->ecx = game_guest_read_u8(r->edi + 2u);
    r->ecx = game_bone_matrix_select(r->ecx, false, &r->eax);
    game_call_pushed(0x000575ecu, GAME_FN_MATRIX_LOAD);
    r->ecx = frame + 0x70u;
    game_call_pushed(0x000575f5u, GAME_FN_MATRIX_GET_TRANSLATION);
    r->eax = frame + 0x70u;
    game_guest_push32(r->eax);
    game_guest_push32(r->esi);
    game_guest_push32(GAME_GUEST_VERTEX_OFFSET);
    game_call_pushed(0x00057605u, GAME_FN_WIND_SAMPLE);
    {
        const float k = game_guest_read_f32(r->edi + 0x30u);

        for (uint32_t lane = 0u; lane < 0x0cu; lane += 4u) {
            const uint32_t at = GAME_GUEST_VERTEX_OFFSET + lane;

            game_guest_write_f32(at, game_guest_read_f32(at) * k);
        }
    }
    r->eax = game_guest_read_u8(r->edi + 6u);
    r->ecx = game_guest_read_u8(r->edi + 5u);
    x5 = game_guest_read_f32(r->edi + 0x14u);
    r->eax *= r->ecx;
    x4 = game_guest_read_f32(r->edi + 0x1cu);
    r->ebx = game_guest_read_u32(r->edi + 0x70u);
    r->esi = (r->esi + 3u) & 7u;
    r->esp += 0x0cu;
    x5 = x5 * CLOTH_HALF;
    x4 = x4 * CLOTH_HALF;
    game_guest_write_u32(frame + 0x4cu, r->esi);
    game_guest_write_f32(frame + 0x24u, x5);
    game_guest_write_f32(frame + 0x20u, x4);

    /* Integrate every node, or follow its pin. */
    if ((int32_t)r->eax > 0) {
        r->esi = r->ebx + 0x24u;
        game_guest_write_u32(frame + 0x18u, r->eax);
        do {
            const float mark = game_guest_read_f32(r->esi - 4u);

            r->eax = game_set_ah(r->eax, game_ucomiss_ah(mark, CLOTH_PIN_FROZEN));
            if (mark != CLOTH_PIN_FROZEN) {
                r->eax = game_set_ah(r->eax, game_ucomiss_ah(mark, CLOTH_PIN_BONE));
                if (mark == CLOTH_PIN_BONE) {
                    r->eax = game_guest_read_u8(r->esi);
                    r->eax = game_bone_matrix_select(r->eax, false, NULL);
                    r->ecx = r->eax;
                    game_call_pushed(0x000576ecu, GAME_FN_MATRIX_LOAD);
                    r->ecx = game_guest_read_u32(r->esi + 4u);
                    r->edx = r->ebx;
                    game_call_pushed(0x000576f6u, GAME_FN_MATRIX_TRANSFORM_POINT);
                    x4 = game_guest_read_f32(frame + 0x20u);
                    x5 = game_guest_read_f32(frame + 0x24u);
                } else {
                    r->eax = game_set_ah(r->eax, game_ucomiss_ah(mark, CLOTH_PIN_COPY));
                    if (mark == CLOTH_PIN_COPY) {
                        r->eax = game_guest_read_u32(r->esi + 4u);
                        r->ecx = game_guest_read_u32(r->eax);
                        r->edx = r->ebx;
                        game_guest_write_u32(r->edx, r->ecx);
                        r->ecx = game_guest_read_u32(r->eax + 4u);
                        game_guest_write_u32(r->edx + 4u, r->ecx);
                        r->eax = game_guest_read_u32(r->eax + 8u);
                        game_guest_write_u32(r->edx + 8u, r->eax);
                    } else {
                        grid_integrate_node(frame, x4, x5);
                    }
                }
            }
            r->eax = game_guest_read_u32(frame + 0x18u);
            r->ebx += 0x40u;
            r->esi += 0x40u;
            --r->eax;
            game_guest_write_u32(frame + 0x18u, r->eax);
        } while (r->eax != 0u);
    }

    /* Impulse list at record+0x78: 0x1c-byte entries, bone 0xff ends it. */
    r->esi = game_guest_read_u32(r->edi + 0x78u);
    if (r->esi != 0u) {
        r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi));
        r->ebx |= 0xffu;
        game_guest_write_u8(frame + 0x13u, (uint8_t)r->ebx);
        if ((uint8_t)r->eax != 0xffu) {
            do {
                if ((uint8_t)r->ebx != (uint8_t)r->eax) {
                    r->ebx = game_set_low8(r->ebx, (uint8_t)r->eax);
                    r->eax = (uint8_t)r->ebx;
                    game_guest_write_u8(frame + 0x13u, (uint8_t)r->ebx);
                    r->eax = game_bone_matrix_select(r->eax, false, NULL);
                    r->ecx = r->eax;
                    game_call_pushed(0x000578a3u, GAME_FN_MATRIX_LOAD);
                }
                r->ecx = r->esi + 8u;
                r->edx = frame + 0x50u;
                game_call_pushed(0x000578afu, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO);
                grid_apply_impulse(frame);
                r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi + 0x1cu));
                r->esi += 0x1cu;
            } while ((uint8_t)r->eax != 0xffu);
        }
    }

    /* Distance passes: each column both ways, then each row both ways. */
    r->ebx = game_guest_read_u8(r->edi + 5u);
    r->eax = game_guest_read_u32(r->edi + 0x48u);
    if ((int32_t)r->ebx > 0) {
        r->esi = r->eax + 0x14u;
        do {
            r->ecx = game_guest_read_u8(r->edi + 6u);
            r->eax = game_guest_read_u32(r->esi + 4u);
            r->edx = game_guest_read_u32(r->esi);
            game_guest_push32(r->eax);
            --r->ecx;
            game_guest_push32(r->ecx);
            game_guest_push32(1u);
            game_guest_push32(r->edx);
            game_call_pushed(0x00057b87u, GAME_FN_GRID_DISTANCE);
            r->eax = game_guest_read_u8(r->edi + 6u);
            r->ecx = game_guest_read_u32(r->esi + 4u);
            game_guest_push32(r->ecx);
            r->ecx = game_guest_read_u32(r->esi);
            r->edx = r->eax - 1u;
            game_guest_push32(r->edx);
            r->eax <<= 6;
            r->edx = r->eax + r->ecx - 0x40u;
            game_guest_push32(0xffffffffu);
            game_guest_push32(r->edx);
            game_call_pushed(0x00057ba4u, GAME_FN_GRID_DISTANCE);
            r->esp += 0x20u;
            r->esi += 0x1cu;
            --r->ebx;
        } while (r->ebx != 0u);
    }
    r->eax = game_guest_read_u8(r->edi + 6u);
    r->ebx = game_guest_read_u32(r->edi + 0x70u);
    r->esi = 0u;
    if ((int32_t)r->eax > 0) {
        do {
            r->ecx = game_guest_read_u32(r->edi + 0x4cu);
            r->edx = game_guest_read_u32(r->ecx + r->esi * 4u);
            r->ecx = game_guest_read_u8(r->edi + 5u);
            game_guest_push32(r->edx);
            --r->ecx;
            game_guest_push32(r->ecx);
            game_guest_push32(r->eax);
            game_guest_push32(r->ebx);
            game_call_pushed(0x00057bd4u, GAME_FN_GRID_DISTANCE);
            r->eax = game_guest_read_u8(r->edi + 5u);
            r->edx = game_guest_read_u32(r->edi + 0x4cu);
            r->edx = game_guest_read_u32(r->edx + r->esi * 4u);
            r->ecx = r->eax - 1u;
            r->eax = game_guest_read_u8(r->edi + 6u);
            game_guest_push32(r->edx);
            r->edx = r->eax;
            r->eax *= r->ecx;
            game_guest_push32(r->ecx);
            r->edx = 0u - r->edx;
            r->eax <<= 6;
            game_guest_push32(r->edx);
            r->eax += r->ebx;
            game_guest_push32(r->eax);
            game_call_pushed(0x00057bfau, GAME_FN_GRID_DISTANCE);
            r->eax = game_guest_read_u8(r->edi + 6u);
            r->esp += 0x20u;
            ++r->esi;
            r->ebx += 0x40u;
        } while ((int32_t)r->esi < (int32_t)r->eax);
    }

    /* A closed grid also joins its last column to column 0, row by row. */
    if (game_guest_read_u8(r->edi) == 0u) {
        r->esi = game_guest_read_u8(r->edi + 5u);
        r->eax = game_guest_read_u8(r->edi + 6u);
        r->ebx = game_guest_read_u32(r->edi + 0x70u);
        --r->esi;
        r->esi *= r->eax;
        r->esi <<= 6;
        r->esi += r->ebx;
        game_guest_write_u32(frame + 0x18u, 0u);
        if ((int32_t)r->eax > 0) {
            do {
                grid_close_edge(frame);
                r->eax = game_guest_read_u32(frame + 0x18u);
                r->edx = game_guest_read_u8(r->edi + 6u);
                ++r->eax;
                r->ebx += 0x40u;
                r->esi += 0x40u;
                game_guest_write_u32(frame + 0x18u, r->eax);
            } while ((int32_t)r->eax < (int32_t)r->edx);
        }
    }

    /* Floor: stage height + 0.002 under the record bone, 0.001 lower for each
       node down a column. */
    r->eax = game_guest_read_u32(frame + 0x78u);
    r->ecx = game_guest_read_u32(frame + 0x70u);
    game_guest_push32(r->eax);
    game_guest_push32(r->ecx);
    game_guest_push32(GAME_GUEST_STAGE_GROUND);
    game_call_pushed(0x00057f3cu, GAME_FN_GROUND_HEIGHT);
    game_x87_set_st0(game_x87_round(game_x87_st0() + (double)CLOTH_GRID_FLOOR_BIAS));
    r->eax = game_guest_read_u8(r->edi + 5u);
    r->ecx = game_guest_read_u32(r->edi + 0x48u);
    r->esp += 0x0cu;
    game_x87_fstp_f32(frame + 0x18u);
    if ((int32_t)r->eax > 0) {
        x4 = game_guest_read_f32(frame + 0x18u);
        r->esi = r->ecx + 0x14u;
        game_guest_write_u32(frame + 0x1cu, r->eax);
        do {
            float height = x4;

            r->ecx = game_guest_read_u8(r->edi + 6u);
            r->eax = game_guest_read_u32(r->esi);
            if ((int32_t)r->ecx >= 4) {
                r->edx = ((r->ecx - 4u) >> 2) + 1u;
                r->ebx = 0u - r->edx;
                r->ecx = r->ecx + r->ebx * 4u;
                do {
                    for (unsigned k = 0u; k < 4u; ++k) {
                        grid_floor_node(r->eax, height);
                        r->eax += 0x40u;
                        height = height - CLOTH_GRID_FLOOR_STEP;
                    }
                    --r->edx;
                } while (r->edx != 0u);
            }
            if ((int32_t)r->ecx > 0) {
                r->eax += 4u;
                do {
                    grid_floor_node(r->eax - 4u, height);
                    height = height - CLOTH_GRID_FLOOR_STEP;
                    r->eax += 0x40u;
                    --r->ecx;
                } while (r->ecx != 0u);
            }
            r->eax = game_guest_read_u32(frame + 0x1cu);
            r->esi += 0x1cu;
            --r->eax;
            game_guest_write_u32(frame + 0x1cu, r->eax);
        } while (r->eax != 0u);
    }

    /* Open grids flagged 4 collide their first and last columns node by node. */
    if (game_guest_read_u8(r->edi) == 1u && (game_guest_read_u8(r->edi + 0x0cu) & 4u) != 0u) {
        r->edx = game_guest_read_u8(r->edi + 5u);
        r->eax = game_guest_read_u32(r->edi + 0x48u);
        r->edx *= 0x1cu;
        r->esi = game_guest_read_u32(r->eax + 0x14u);
        r->ebx = game_guest_read_u32(r->edx + r->eax - 8u);
        r->eax = game_guest_read_u8(r->edi + 6u);
        if ((int32_t)r->eax > 0) {
            game_guest_write_u32(frame + 0x1cu, r->eax);
            do {
                r->eax = game_guest_read_u32(r->edi + 0x58u);
                game_guest_push32(r->esi);
                game_guest_push32(r->eax);
                game_call_pushed(0x000580eau, GAME_FN_POINT_COLLIDE);
                r->ecx = game_guest_read_u32(r->edi + 0x58u);
                game_guest_push32(r->ebx);
                game_guest_push32(r->ecx);
                game_call_pushed(0x000580f4u, GAME_FN_POINT_COLLIDE);
                r->eax = game_guest_read_u32(r->esp + 0x2cu);
                r->esp += 0x10u;
                r->esi += 0x40u;
                r->ebx += 0x40u;
                --r->eax;
                game_guest_write_u32(frame + 0x1cu, r->eax);
            } while (r->eax != 0u);
        }
    }

    game_guest_push32(r->edi);
    game_call_pushed(0x0005810eu, GAME_FN_GRID_COLLIDE);
    r->esi = game_guest_read_u32(r->esp + 0x50u);
    r->esp += 4u;
}

/* 0x00057550: cdecl (record *records, int32_t count), ret 0. Simulates
   "count" 0x7c-byte cloth grid records unless g_game_tasks_suspended is set.
   A record is skipped when its rows (+6) or columns (+5) are 0, or when it
   uses bone 0x80 (+2) while g_fighter_alt_matrix_draw is clear. Otherwise
   it samples the wind (delay advancing by 3 mod 8 per simulated record) at
   its bone's translation, scales it by +0x30 into g_fighter_vertex_offset,
   integrates or pins every node, applies the impulse list, runs 0x4ed80
   over every column and row in both directions, closes a closed grid,
   clamps the nodes to the floor, and collides through 0x4fb80 / 0x4f9a0.
   The loop counter is written back over the count argument. */
static void fighter_cloth_grid_update(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    uint32_t frame;

    game_guest_push32(r->ebp);
    r->ebp = r->esp;
    r->esp = (r->esp & 0xfffffff0u) - 0x74u;
    r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
    game_guest_push32(r->ebx);
    game_guest_push32(r->esi);
    game_guest_push32(r->edi);
    frame = r->esp;
    if ((uint8_t)r->eax == 0u) {
        r->eax = game_guest_read_u32(r->ebp + 0x0cu);
        r->esi = 0u;
        if ((int32_t)r->eax > 0) {
            r->edi = game_guest_read_u32(r->ebp + 8u);
            do {
                grid_update_record(frame);
                r->eax = game_guest_read_u32(r->ebp + 0x0cu);
                --r->eax;
                r->edi += 0x7cu;
                game_guest_write_u32(r->ebp + 0x0cu, r->eax);
            } while ((int32_t)r->eax > 0);
        }
    }
    r->edi = game_guest_pop32();
    r->esi = game_guest_pop32();
    r->ebx = game_guest_pop32();
    r->esp = r->ebp;
    r->ebp = game_guest_pop32();
    kernel_return_caller_cleanup(r->eax);
}

RecompFunction recomp_fighter_cloth_grid_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00057550u: return fighter_cloth_grid_update;
    default: return NULL;
    }
}
