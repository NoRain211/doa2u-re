/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter cloth strand simulation, 0x51f20-0x535a8.

   0x51f20 (fighter_cloth_strand_update) walks a fighter's 0x7c-byte cloth
   strands. Per strand it publishes the strand's bone matrix, transforms the
   segment roots into g_cloth_segment_roots (0x84a348) and the rest vectors
   into g_cloth_rest_vectors (0x84a6c8), reads the wind history and the floor
   height, then runs byte +0x06 substeps. Each substep pulls every segment
   vector (g_cloth_segment_vectors, 0x84a508) towards its rest pose plus the
   wind, caps it, scales it to its length, keeps it above the floor, relaxes
   the segment-to-segment distances, optionally turns the chain for its yaw
   limit, collides it with the strand's collision shapes through 0x4ce80
   (game_cloth_collide.c) and writes the result into the per-substep output
   tables. After all strands it draws them unless bit 15 of
   g_fighter_render_options is set.

   Rollback SyncTest hashes guest RAM, and the original leaves values in its
   stack frame that later code reads back, so this body is a register-level
   translation on recomp_runtime.registers: the guest frame, its alignment,
   saved registers, the spill slots and every callee's stack pointer, return
   address and callee-saved registers match the original at each call. Every
   callee goes through kernel_call_guest_at, so a bound native replacement is
   used when RECOMP_DECOMP selects it. XMM registers are not written back to
   recomp_runtime: no caller or callee here reads one across a call. */
#include "game_fighter_cloth_passes.h"

enum {
    /* g_skin_matrix_stack is reset to this base per call. */
    GUEST_SKIN_MATRIX_STACK_BASE = 0x0084a888u
};

/* Three dword moves, as MOV EBX,[s]; MOV [d],EBX; ... MOV reg,[s+8]. */
static void copy_vec3(uint32_t destination, uint32_t source)
{
    game_guest_write_u32(destination, game_guest_read_u32(source));
    game_guest_write_u32(destination + 4u, game_guest_read_u32(source + 4u));
    game_guest_write_u32(destination + 8u, game_guest_read_u32(source + 8u));
}

/* ------------------------------------------------------------------ */
/* 0x00051f20: cdecl (strands, count).                                 */
/* ------------------------------------------------------------------ */

/* One 0x7c-byte cloth strand, as far as 0x51f20 reads it:
     +0x00 u8  closed chain (0) or open (1); rewritten by flag 0x2
     +0x02 u8  bone matrix index; 0x80 needs g_fighter_alt_matrix_draw
     +0x03 u8  draw the object after skinning
     +0x04 u8  object slot, 0xff skips drawing
     +0x05 u8  segment count
     +0x06 u8  substeps, 0 skips the simulation
     +0x07 u8  pairs relaxed forwards in an open chain
     +0x08 u8  yaw limit active; +0x09 yaw limit has a side bias
     +0x0c u32 flags: 0x2 detach the tip, 0x4 attachment pass, 0x8 roots
               from the vertex buffer, 0x10 always pull (g_cloth_always_pull
               corrects every pair, not only the stretched ones), 0x180
               alternate skinning, bits 28-31 substep the tip reattaches at
     +0x14 f32 gravity (halved per substep)
     +0x18 f32 rest pull
     +0x1c f32 damping of the carried displacement
     +0x28 f32 rest vector scale
     +0x2c f32 follow the previous substep's output
     +0x30 f32 wind scale
     +0x34 f32 longest step
     +0x48 u32 0x1c-byte segment records {..., +0x14 output table, +0x18
               segment length}
     +0x4c u32 f32 relax length per substep
     +0x50 u32 vec4 root positions
     +0x58 u32 collision shape list (0x4ce80, 0x4bfe0)
     +0x5c u32 chain descriptor for 0x4fd00
     +0x60 u32 vertex byte offsets, -1 takes the root position
     +0x64 u32 yaw limit record
     +0x68 u32 alternate skinning data */


/* 0x521a8-0x522a1: roots and rest vectors into bone space. */
static void cloth_strand_roots(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    r->ecx = game_guest_read_u32(sp + 0x28u);
    game_call_at(sp, 0x000521b1u, GAME_FN_MATRIX_LOAD, NULL, 0u);
    r->ecx = sp + 0xe0u;
    game_call_at(sp, 0x000521bdu, GAME_FN_MATRIX_GET_TRANSLATION, NULL, 0u);
    r->eax = game_guest_read_u32(entry + 4u);
    r->ebx = game_guest_read_u32(r->eax + 0x50u);
    r->edi = game_guest_read_u32(r->eax + 0x48u);
    r->esi = GAME_GUEST_CLOTH_ROOTS;
    game_guest_write_u32(sp + 0x20u, GAME_GUEST_CLOTH_REST);
    if ((game_guest_read_u8(r->eax + 0x0cu) & 8u) != 0u) {
        r->ecx = game_guest_read_u32(sp + 0x18u);
        r->eax = game_guest_read_u32(r->ecx + 0x24u);
        game_call_at(sp, 0x000521efu, GAME_FN_VB_LOCK, (const uint32_t[]){ r->eax, 0x80u }, 2u);
        game_guest_write_u32(sp + 0x18u, r->eax);
        r->eax = game_guest_read_u32(entry + 4u);
        r->edx = game_guest_read_u32(r->eax + 0x60u);
        r->eax = game_guest_read_u8(r->eax + 5u);
        game_guest_write_u32(sp + 0x20u, r->edx);
        if ((int32_t)r->eax <= 0) return;
        game_guest_write_u32(sp + 0x28u, r->eax);
        do {
            r->eax = game_guest_read_u32(game_guest_read_u32(sp + 0x20u));
            game_transform_at(sp, 0x0005222cu, GAME_FN_MATRIX_TRANSFORM_POINT, r->eax == 0xffffffffu
                ? r->ebx : game_guest_read_u32(sp + 0x18u) + r->eax, r->esi);
            game_transform_at(sp, 0x00052239u, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO, r->edi,
                r->esi + 0x380u);
            r->ecx = game_guest_read_u32(sp + 0x20u) + 4u;
            r->ebx += 0x10u;
            r->esi += 0x10u;
            r->edi += 0x1cu;
            r->eax = game_guest_read_u32(sp + 0x28u) - 1u;
            game_guest_write_u32(sp + 0x20u, r->ecx);
            game_guest_write_u32(sp + 0x28u, r->eax);
        } while (r->eax != 0u);
        return;
    }
    r->edx = game_guest_read_u32(entry + 4u);
    r->eax = game_guest_read_u8(r->edx + 5u);
    if ((int32_t)r->eax <= 0) return;
    game_guest_write_u32(sp + 0x28u, r->eax);
    do {
        game_transform_at(sp, 0x00052279u, GAME_FN_MATRIX_TRANSFORM_POINT, r->ebx, r->esi);
        r->ebx += 0x10u;
        r->esi += 0x10u;
        game_transform_at(sp, 0x0005228au, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO, r->edi,
            game_guest_read_u32(sp + 0x20u));
        r->edx = game_guest_read_u32(sp + 0x20u) + 0x10u;
        r->edi += 0x1cu;
        r->eax = game_guest_read_u32(sp + 0x28u) - 1u;
        game_guest_write_u32(sp + 0x20u, r->edx);
        game_guest_write_u32(sp + 0x28u, r->eax);
    } while (r->eax != 0u);
}

/* 0x523d0-0x527c6: one segment of a substep. EDI = rest vector + 8. */
static void cloth_step_segment(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    const float x5 = game_guest_read_f32(sp + 0x6cu);
    float x0, x1, x2, x3, x4;
    uint32_t lane;

    x1 = game_guest_read_f32(sp + 0x68u);
    r->eax = game_guest_read_u32(sp + 0x44u);
    r->esi = game_guest_read_u32(r->eax - 4u);
    x0 = game_guest_read_f32(r->eax);
    r->ebx = game_guest_read_u32(sp + 0x18u);
    game_guest_vec4_op(sp + 0x34u, r->esi + r->ebx, r->edi - 0x388u, true);
    r->esi += r->ebx;
    game_guest_write_f32(sp + 0x58u, x0);
    r->edx = sp + 0x34u;

    /* Displacement since the last substep, plus the wind, damped. Each
       x/y/z pass touches distinct lanes, so lane order does not matter. */
    for (lane = 0u; lane < 12u; lane += 4u) {
        game_guest_add_f32(sp + 0x34u + lane, sp + 0x34u + lane, GAME_GUEST_VERTEX_OFFSET + lane);
    }
    for (lane = 0u; lane < 12u; lane += 4u) {
        game_guest_add_f32(r->esi + 0x20u + lane, sp + 0x34u + lane, r->esi + 0x20u + lane);
    }
    for (lane = 0u; lane < 12u; lane += 4u) {
        game_guest_sub_f32(r->esi + 0x20u + lane, r->esi + 0x20u + lane, r->esi + 0x30u + lane);
    }
    r->ebx = game_guest_read_u32(entry + 4u);
    for (lane = 0u; lane < 12u; lane += 4u) {
        game_guest_write_f32(r->esi + 0x20u + lane,
            game_guest_read_f32(r->esi + 0x20u + lane) * x1);
    }
    r->eax = game_guest_read_u32(sp + 0x34u);
    x0 = game_guest_read_f32(r->esi + 0x24u) - game_guest_read_f32(sp + 0xb0u);
    game_guest_write_u32(r->esi + 0x30u, r->eax);
    r->ecx = game_guest_read_u32(sp + 0x38u);
    game_guest_write_u32(r->esi + 0x34u, r->ecx);
    r->edx = game_guest_read_u32(sp + 0x3cu);
    game_guest_write_f32(r->esi + 0x24u, x0);
    game_guest_write_u32(r->esi + 0x38u, r->edx);

    /* Step = pull * displacement + carried displacement + rest vector. */
    x0 = game_guest_read_f32(r->ebx + 0x18u);
    x2 = game_guest_read_f32(sp + 0x38u);
    x3 = game_guest_read_f32(sp + 0x3cu);
    x1 = x0 * game_guest_read_f32(sp + 0x34u);
    x2 = x2 * x0;
    x3 = x3 * x0;
    game_guest_write_f32(sp + 0x34u, x1);
    game_guest_write_f32(sp + 0x38u, x2);
    game_guest_write_f32(sp + 0x3cu, x3);
    for (lane = 0u; lane < 12u; lane += 4u) {
        game_guest_add_f32(sp + 0x34u + lane, r->esi + 0x20u + lane, sp + 0x34u + lane);
    }
    game_guest_add_f32(sp + 0x34u, sp + 0x34u, r->edi - 8u);
    game_guest_add_f32(sp + 0x38u, r->edi - 4u, sp + 0x38u);
    game_guest_add_f32(sp + 0x3cu, sp + 0x3cu, r->edi);
    r->ecx = r->edi - 8u;
    x0 = game_guest_read_f32(r->ebx + 0x28u);
    game_guest_write_f32(r->ecx, x0 * game_guest_read_f32(r->ecx));
    r->eax = game_set_ah(r->eax,
        game_ucomiss_ah(x5, game_guest_read_f32(GAME_GUEST_F32_ZERO_ADDR)));
    game_guest_write_f32(r->edi - 4u, game_guest_read_f32(r->edi - 4u) * x0);
    game_guest_write_f32(r->edi, x0 * game_guest_read_f32(r->edi));
    if (!(x5 == game_guest_read_f32(GAME_GUEST_F32_ZERO_ADDR))) {
        /* Follow the previous substep's output vector. */
        r->eax = game_guest_read_u32(sp + 0x20u);
        if (r->eax != 0u) r->ecx = r->esi - 0x30u;
        game_guest_vec4_op(sp + 0xc0u, r->ecx, r->esi + 0x10u, true);
        r->eax = sp + 0xc0u;
        for (lane = 0u; lane < 12u; lane += 4u) {
            x0 = game_guest_read_f32(sp + 0xc0u + lane) * x5;
            game_guest_write_f32(sp + 0xc0u + lane, x0);
            game_guest_write_f32(sp + 0x34u + lane, x0 + game_guest_read_f32(sp + 0x34u + lane));
        }
    }

    /* Cap the step at +0x34. */
    r->ecx = sp + 0x34u;
    game_call_at(sp, 0x00052631u, GAME_FN_VEC3_LENGTH, NULL, 0u);
    game_x87_fstp_f32(sp + 0x2cu);
    game_x87_push((double)game_guest_read_f32(r->ebx + 0x34u));
    game_x87_push((double)game_guest_read_f32(sp + 0x2cu));
    if (game_x87_fcomip_pop2()) {
        x0 = game_guest_read_f32(r->ebx + 0x34u) / game_guest_read_f32(sp + 0x2cu);
        game_guest_write_f32(sp + 0x34u, x0 * game_guest_read_f32(sp + 0x34u));
        game_guest_write_f32(sp + 0x38u, game_guest_read_f32(sp + 0x38u) * x0);
        game_guest_write_f32(sp + 0x3cu, game_guest_read_f32(sp + 0x3cu) * x0);
    }

    /* New segment vector = output vector + step, scaled to its length. */
    r->edx = game_guest_read_u32(sp + 0x58u);
    r->ecx = sp + 0x34u;
    r->ebx = r->edi - 0x1c8u;
    game_guest_vec4_op(r->ebx, r->esi + 0x10u, sp + 0x34u, false);
    game_call_at(sp, 0x0005269eu, GAME_FN_VEC3_SET_LENGTH,
        (const uint32_t[]){ r->ebx, r->edx }, 2u);
    x1 = game_guest_read_f32(r->edi - 0x1c4u);
    x0 = game_guest_read_f32(sp + 0x58u);
    x4 = game_guest_read_f32(r->edi - 0x384u);
    x2 = 0.0f;
    if (x1 > x0) {
        game_guest_write_f32(r->edi - 0x1c4u, x0);
    } else {
        x1 = x2 - x0;
        if (x1 > game_guest_read_f32(r->edi - 0x1c4u)) game_guest_write_f32(r->edi - 0x1c4u, x1);
    }

    /* Keep the segment end above the floor. */
    x1 = game_guest_read_f32(r->edi - 0x1c4u);
    x3 = game_guest_read_f32(sp + 0x28u);
    x1 = x1 + x4;
    if (!(x3 > x1)) return;
    x1 = x3 - x4;
    game_guest_write_f32(sp + 0x90u, x1);
    if (x3 > x4 && x1 > x0) {
        game_guest_write_f32(r->ebx, x2);
        game_guest_write_f32(r->edi - 0x1c0u, x2);
    } else {
        x3 = game_guest_read_f32(r->ebx);
        game_guest_write_f32(r->edi - 0x1c4u, x2);
        r->eax = game_set_ah(r->eax, game_ucomiss_ah(x3, x2));
        if (x3 == x2) {
            x3 = game_guest_read_f32(r->edi - 0x1c0u);
            r->eax = game_set_ah(r->eax, game_ucomiss_ah(x3, x2));
            if (x3 == x2) {
                x3 = game_guest_read_f32(GAME_GUEST_F32_ONE_ADDR);
                game_guest_write_f32(r->ebx, x3);
            }
        }
        x3 = x1;
        x0 = x0 * x0;
        x3 = x3 * x1;
        x0 = x0 - x3;
        if (x0 > x2) {
            game_guest_write_f32(sp + 0x88u, x0);
        } else {
            x2 = x2 - x0;
            game_guest_write_f32(sp + 0x88u, x2);
        }
        r->eax = game_guest_read_u32(sp + 0x88u);
        game_call_arg1(sp, 0x00052792u, GAME_FN_FAST_SQRT, r->eax);
        game_x87_fstp_f32(sp - 4u);
        game_call_at(sp, 0x0005279bu, GAME_FN_VEC3_SET_LENGTH,
            (const uint32_t[]){ r->ebx, game_guest_read_u32(sp - 4u) }, 2u);
        x0 = game_guest_read_f32(sp + 0x90u);
    }
    game_guest_write_f32(r->edi - 0x1c4u, x0);
}


/* Writes one segment's root and vector to its output table, then moves
   the root along the vector (vector + root, except where noted). */
static void cloth_output_segment(uint32_t table, uint32_t offset,
    uint32_t root, uint32_t vector, bool root_first_x)
{
    copy_vec3(table + offset, root);
    copy_vec3(table + offset + 0x10u, vector);
    if (root_first_x) game_guest_add_f32(root, root, vector);
    else game_guest_add_f32(root, vector, root);
    game_guest_add_f32(root + 4u, vector + 4u, root + 4u);
    game_guest_add_f32(root + 8u, vector + 8u, root + 8u);
}

/* 0x530ac-0x5339e: collisions, then the substep's output. */
static void cloth_output(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    r->edi = game_guest_read_u32(entry + 4u);
    if (game_guest_read_u8(r->edi) == 1u && (game_guest_read_u8(r->edi + 0x0cu) & 4u) != 0u) {
        r->esi = game_guest_read_u32(sp + 0x58u);
        r->eax = game_guest_read_u32(r->edi + 0x58u);
        game_call_at(sp, 0x000530d2u, GAME_FN_POSE_CONSTRAINTS, (const uint32_t[]){
            r->eax, r->esi, GAME_GUEST_CLOTH_ROOTS, GAME_GUEST_CLOTH_VECTORS }, 4u);
        r->eax = game_guest_read_u8(r->edi + 5u) << 4;
        r->ecx = r->eax + (GAME_GUEST_CLOTH_VECTORS - 0x10u);
        r->edx = r->eax + (GAME_GUEST_CLOTH_ROOTS - 0x10u);
        r->eax = game_guest_read_u32(r->edi + 0x58u);
        game_call_at(sp - 0x10u, 0x000530f1u, GAME_FN_POSE_CONSTRAINTS,
            (const uint32_t[]){ r->eax, r->esi, r->edx, r->ecx }, 4u);
    }
    game_call_at(sp, 0x00053104u, GAME_FN_SEGMENT_COLLIDE,
        (const uint32_t[]){ r->edi, GAME_GUEST_CLOTH_ROOTS, GAME_GUEST_CLOTH_VECTORS }, 3u);
    r->ecx = game_guest_read_u32(r->edi + 0x48u);
    r->edi = game_guest_read_u8(r->edi + 5u);
    r->esi = GAME_GUEST_CLOTH_VECTORS;
    r->eax = GAME_GUEST_CLOTH_ROOTS;
    game_guest_write_u32(sp + 0x18u, r->esi);
    if ((int32_t)r->edi >= 4) {
        const uint32_t groups = ((r->edi - 4u) >> 2) + 1u;

        r->edx = game_guest_read_u32(sp + 0x20u) << 6;
        game_guest_write_u32(sp + 0x1cu, groups);
        game_guest_write_u32(sp + 0x24u, r->edi - groups * 4u);
        do {
            const uint32_t vectors = game_guest_read_u32(sp + 0x18u);

            cloth_output_segment(game_guest_read_u32(r->ecx + 0x14u), r->edx, r->eax,
                vectors, false);
            cloth_output_segment(game_guest_read_u32(r->ecx + 0x30u), r->edx, r->eax + 0x10u,
                r->eax + 0x1d0u, true);
            cloth_output_segment(game_guest_read_u32(r->ecx + 0x4cu), r->edx, r->eax + 0x20u,
                r->eax + 0x1e0u, false);
            cloth_output_segment(game_guest_read_u32(r->ecx + 0x68u), r->edx, r->eax + 0x30u,
                r->eax + 0x1f0u, true);
            /* Leftovers of the last dword moves. */
            r->ebx = game_guest_read_u32(r->eax + 0x1f4u);
            r->esi = vectors + 0x40u;
            r->edi = game_guest_read_u32(sp + 0x1cu) - 1u;
            r->ecx += 0x70u;
            r->eax += 0x40u;
            game_guest_write_u32(sp + 0x18u, r->esi);
            game_guest_write_u32(sp + 0x1cu, r->edi);
        } while (r->edi != 0u);
        r->edi = game_guest_read_u32(sp + 0x24u);
    }
    if ((int32_t)r->edi > 0) {
        r->edx = game_guest_read_u32(sp + 0x20u) << 6;
        game_guest_write_u32(sp + 0x18u, r->edx);
        r->ecx += 0x14u;
        game_guest_write_u32(sp + 0x1cu, r->edi);
        for (;;) {
            copy_vec3(game_guest_read_u32(r->ecx) + r->edx, r->eax);
            r->edx = game_guest_read_u32(r->ecx) + game_guest_read_u32(sp + 0x18u) + 0x10u;
            copy_vec3(r->edx, r->esi);
            r->ebx = game_guest_read_u32(r->esi + 4u);
            r->edi = game_guest_read_u32(r->esi + 8u);
            game_guest_add_f32(r->eax, r->esi, r->eax);
            r->edx = game_guest_read_u32(sp + 0x1cu);
            game_guest_add_f32(r->eax + 4u, r->esi + 4u, r->eax + 4u);
            game_guest_add_f32(r->eax + 8u, r->esi + 8u, r->eax + 8u);
            r->ecx += 0x1cu;
            r->eax += 0x10u;
            r->esi += 0x10u;
            r->edx -= 1u;
            game_guest_write_u32(sp + 0x1cu, r->edx);
            /* DEC EDX; JNZ: the counter decides, then EDX reloads the offset. */
            if (r->edx == 0u) break;
            r->edx = game_guest_read_u32(sp + 0x18u);
        }
    }
}

/* 0x533a0-0x5343f: a chain with flag 0x2 reattaches its tip. */
static void cloth_reattach_tip(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    r->ecx = game_guest_read_u32(entry + 4u);
    if ((game_guest_read_u8(r->ecx + 0x0cu) & 2u) == 0u || game_guest_read_u8(r->ecx) != 0u) {
        return;
    }
    r->eax = game_guest_read_u8(r->ecx + 5u);
    r->esi = game_guest_read_u32(r->ecx + 0x48u);
    r->ecx = game_guest_read_u32(sp + 0x20u) << 6;
    r->edx = game_guest_read_u32(r->eax * 0x1cu + r->esi + 0x14u) + r->ecx;
    r->esi = game_guest_read_u32(r->esi + 0x14u) + r->ecx;
    copy_vec3(r->edx, r->esi);
    r->edi = r->edx;
    r->ebx = game_guest_read_u32(r->esi + 4u);
    r->edx += 0x10u;
    r->esi += 0x10u;
    copy_vec3(r->edx, r->esi);
    r->eax <<= 4;
    copy_vec3(r->eax + GAME_GUEST_CLOTH_ROOTS, GAME_GUEST_CLOTH_ROOTS);
    r->edx = r->eax + GAME_GUEST_CLOTH_VECTORS;
    copy_vec3(r->edx, GAME_GUEST_CLOTH_VECTORS);
    r->eax = game_guest_read_u32(GAME_GUEST_CLOTH_VECTORS + 8u);
    r->ecx = game_guest_read_u32(entry + 4u);
}

/* 0x51f70-0x534b1: one strand. */
static void cloth_strand_simulate(RecompRegisters *r, uint32_t sp, uint32_t entry)
{
    const uint32_t strand_slot = entry + 4u;

    r->eax = game_guest_read_u32(strand_slot);
    if (game_guest_read_u8(r->eax + 2u) == 0x80u) {
        r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_ALT_MATRIX_DRAW));
        if ((r->eax & 0xffu) == 0u) return;
        r->eax = game_guest_read_u32(strand_slot);
    }
    game_guest_write_u32(GAME_GUEST_CLOTH_ALWAYS_PULL, 0u);
    if ((game_guest_read_u8(r->eax + 0x0cu) & 0x10u) != 0u) {
        game_guest_write_u32(GAME_GUEST_CLOTH_ALWAYS_PULL, 1u);
    }
    r->ecx = game_guest_read_u8(r->eax + 2u);
    r->edx = game_bone_matrix_select(r->ecx, false, &r->esi);
    {
        const float gravity = game_guest_read_f32(r->eax + 0x14u)
            * game_guest_read_f32(GAME_GUEST_F32_HALF_ADDR);

        r->esi = game_guest_read_u32(GAME_GUEST_FIGHTER_OBJECTS);
        game_guest_write_u32(sp + 0x28u, r->edx);
        r->edx = game_guest_read_u8(r->eax + 4u);
        r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
        r->edx = game_guest_read_u32(r->esi + r->edx * 4u);
        game_guest_write_u32(sp + 0x18u, r->edx);
        game_guest_write_f32(sp + 0xb0u, gravity);
    }
    if ((r->eax & 0xffu) != 0u) return;
    r->esi = game_guest_read_u32(strand_slot);
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi + 6u));
    if ((r->eax & 0xffu) != 0u) {
        r->edi = game_guest_read_u32(r->esi + 0x64u);
        game_guest_write_u32(sp + 0x50u, r->edi);
        game_guest_write_u8(r->esi + 8u, 0u);
        game_guest_write_u8(r->esi + 9u, 0u);
        if (r->edi != 0u) game_cloth_yaw_setup(r, sp, entry);
        cloth_strand_roots(r, sp, entry);
    }

    /* Wind history and the floor under the strand's origin. */
    r->esi = game_guest_read_u32(sp + 0x78u);
    r->eax = sp + 0xe0u;
    game_call_at(sp, 0x000522bau, GAME_FN_WIND_SAMPLE,
        (const uint32_t[]){ GAME_GUEST_VERTEX_OFFSET, r->esi, r->eax }, 3u);
    r->ecx = game_guest_read_u32(sp + 0xe8u);
    r->edx = game_guest_read_u32(sp + 0xe0u);
    r->esi = (r->esi + 3u) & 7u;
    game_guest_write_u32(sp + 0x78u, r->esi);
    r->esi = game_guest_read_u32(strand_slot);
    {
        const float wind = game_guest_read_f32(r->esi + 0x30u);

        for (uint32_t lane = 0u; lane < 12u; lane += 4u) {
            game_guest_write_f32(GAME_GUEST_VERTEX_OFFSET + lane,
                wind * game_guest_read_f32(GAME_GUEST_VERTEX_OFFSET + lane));
        }
    }
    game_call_at(sp - 0x0cu, 0x0005231fu, GAME_FN_GROUND_HEIGHT,
        (const uint32_t[]){ GAME_GUEST_STAGE_GROUND, r->edx, r->ecx }, 3u);
    game_x87_set_st0(game_x87_round(game_x87_st0()
        + (double)game_guest_read_f32(GAME_GUEST_F32_FLOOR_BIAS_ADDR)));
    r->eax = game_set_low8(r->eax, game_guest_read_u8(r->esi + 6u));
    game_x87_fstp_f32(sp + 0x28u);
    game_guest_write_f32(sp + 0x68u, game_guest_read_f32(r->esi + 0x1cu));
    game_guest_write_f32(sp + 0x6cu, game_guest_read_f32(r->esi + 0x2cu));
    game_guest_write_u32(sp + 0x20u, 0u);

    if ((r->eax & 0xffu) != 0u) {
        do {
            /* 0x52363: the substep. */
            r->eax = game_guest_read_u32(strand_slot);
            r->ecx = game_guest_read_u32(r->eax + 0x0cu);
            r->edx = game_guest_read_u32(r->eax + 0x48u);
            if ((r->ecx & 2u) != 0u) {
                r->esi = game_guest_read_u32(sp + 0x20u);
                if (r->esi == 0u) {
                    r->ecx = game_set_low8(r->ecx, game_guest_read_u8(r->eax + 5u));
                    game_guest_write_u8(sp + 0x33u, r->ecx);
                    r->ecx = game_set_low8(r->ecx, r->ecx - 1u);
                    game_guest_write_u8(r->eax, 0u);
                    game_guest_write_u8(r->eax + 5u, r->ecx);
                } else {
                    r->ecx = (r->ecx >> 28) + 1u;
                    if (r->esi == r->ecx) {
                        r->ecx = game_set_low8(r->ecx, game_guest_read_u8(sp + 0x33u));
                        game_guest_write_u8(r->eax, 1u);
                        game_guest_write_u8(r->eax + 5u, r->ecx);
                    }
                }
            }
            r->eax = game_guest_read_u8(r->eax + 5u);
            if ((int32_t)r->eax > 0) {
                r->ecx = game_guest_read_u32(sp + 0x20u) << 6;
                r->edx += 0x18u;
                game_guest_write_u32(sp + 0x18u, r->ecx);
                game_guest_write_u32(sp + 0x44u, r->edx);
                r->edi = GAME_GUEST_CLOTH_REST + 8u;
                game_guest_write_u32(sp + 0x1cu, r->eax);
                do {
                    cloth_step_segment(r, sp, entry);
                    r->edx = game_guest_read_u32(sp + 0x44u) + 0x1cu;
                    r->edi += 0x10u;
                    r->eax = game_guest_read_u32(sp + 0x1cu) - 1u;
                    game_guest_write_u32(sp + 0x44u, r->edx);
                    game_guest_write_u32(sp + 0x1cu, r->eax);
                } while (r->eax != 0u);
            }

            r->ebx = game_guest_read_u32(strand_slot);
            r->ecx = game_guest_read_u32(r->ebx + 0x4cu);
            r->edx = game_guest_read_u32(sp + 0x20u);
            game_guest_write_f32(sp + 0x4cu, game_guest_read_f32(r->ecx + r->edx * 4u));
            game_cloth_relax(r, sp);
            if (game_guest_read_u32(sp + 0x50u) != 0u) game_cloth_yaw_pass(r, sp, entry);
            cloth_output(r, sp, entry);
            cloth_reattach_tip(r, sp, entry);

            /* 0x53442: the floor drops a little per substep. */
            r->eax = game_guest_read_u32(sp + 0x20u);
            r->ecx = game_guest_read_u8(r->ecx + 6u);
            game_guest_sub_f32(sp + 0x28u, sp + 0x28u, GAME_GUEST_F32_FLOOR_STEP_ADDR);
            r->eax += 1u;
            game_guest_write_u32(sp + 0x20u, r->eax);
        } while ((int32_t)r->eax < (int32_t)r->ecx);
    }

    /* 0x5346b: the final roots go to the last substep's output tables. */
    r->edx = game_guest_read_u32(strand_slot);
    r->eax = game_guest_read_u32(r->edx + 0x48u);
    r->edx = game_guest_read_u8(r->edx + 5u);
    r->ecx = GAME_GUEST_CLOTH_ROOTS;
    if ((int32_t)r->edx <= 0) return;
    r->esi = game_guest_read_u32(sp + 0x20u) << 6;
    game_guest_write_u32(sp + 0x18u, r->esi);
    r->eax += 0x14u;
    do {
        r->esi = game_guest_read_u32(r->eax) + game_guest_read_u32(sp + 0x18u);
        r->edi = r->ecx;
        copy_vec3(r->esi, r->edi);
        r->ebx = game_guest_read_u32(r->edi + 4u);
        r->edi = game_guest_read_u32(r->edi + 8u);
        r->eax += 0x1cu;
        r->ecx += 0x10u;
        r->edx -= 1u;
    } while (r->edx != 0u);
}

/* 0x534da-0x5359c: skin and draw every strand. */
static void cloth_strands_draw(RecompRegisters *r, uint32_t sp)
{
    if (((game_guest_read_u32(GAME_GUEST_FIGHTER_RENDER_OPTIONS) >> 15) & 1u) != 0u) return;
    if ((int32_t)r->eax <= 0) return;
    game_guest_write_u32(sp + 0x54u, r->eax);
    do {
        r->ecx = game_set_low8(r->ecx, game_guest_read_u8(r->edi + 4u));
        if ((r->ecx & 0xffu) != 0xffu) {
            /* The palette path also leaves the matrix in EAX; it is dead. */
            r->ebx = game_bone_matrix_select(game_guest_read_u8(r->edi + 2u), false, &r->edx);
            r->eax = r->ecx & 0xffu;
            r->ecx = game_guest_read_u32(GAME_GUEST_FIGHTER_OBJECTS);
            r->esi = game_guest_read_u32(r->ecx + r->eax * 4u);
            r->eax = game_set_low8(r->eax, game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED));
            if ((r->eax & 0xffu) == 0u) {
                const uint32_t arguments[2] = { r->edi, r->esi };
                bool alternate = false;

                if ((game_guest_read_u32(r->edi + 0x0cu) & 0x180u) != 0u) {
                    r->eax = game_guest_read_u32(r->edi + 0x68u);
                    alternate = r->eax != 0u;
                }
                game_call_at(sp, alternate ? 0x0005355eu : 0x00053567u,
                    alternate ? GAME_FN_STRAND_SKIN_ALT : GAME_FN_STRAND_SKIN, arguments, 2u);
                r->eax = game_guest_read_u32(r->edi + 0x5cu);
                if (r->eax != 0u) {
                    game_call_at(sp, 0x00053578u, GAME_FN_CHAIN_CONSTRAIN,
                        (const uint32_t[]){ r->esi, r->eax }, 2u);
                }
            }
            r->eax = game_set_low8(r->eax, game_guest_read_u8(r->edi + 3u));
            if ((r->eax & 0xffu) != 0u) {
                r->ecx = r->ebx;
                game_call_at(sp, 0x00053589u, GAME_FN_MATRIX_LOAD, NULL, 0u);
                r->ecx = r->esi;
                game_call_at(sp, 0x00053590u, GAME_FN_MODEL_DRAW, NULL, 0u);
            }
        }
        r->eax = game_guest_read_u32(sp + 0x54u) - 1u;
        r->edi += 0x7cu;
        game_guest_write_u32(sp + 0x54u, r->eax);
    } while (r->eax != 0u);
}

static void fighter_cloth_strand_update(void)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t entry = r->esp;
    const uint32_t frame_top = (entry - 4u) & 0xfffffff0u;
    const uint32_t sp = frame_top - 0x180u;
    const uint32_t saved_ebx = r->ebx;
    const uint32_t saved_esi = r->esi;
    const uint32_t saved_edi = r->edi;
    const uint32_t saved_ebp = r->ebp;

    /* PUSH EBP; MOV EBP,ESP; AND ESP,-16; SUB ESP,0x174; PUSH EBX/ESI/EDI. */
    game_guest_write_u32(entry - 4u, saved_ebp);
    r->ebp = entry - 4u;
    game_guest_write_u32(frame_top - 0x178u, saved_ebx);
    game_guest_write_u32(frame_top - 0x17cu, saved_esi);
    game_guest_write_u32(frame_top - 0x180u, saved_edi);

    r->eax = game_guest_read_u32(entry + 8u);
    r->edi = game_guest_read_u32(entry + 4u);
    game_guest_write_f32(sp + 0x58u, 0.0f);
    game_guest_write_u8(sp + 0x33u, 0u);
    game_guest_write_u32(GAME_GUEST_SKIN_MATRIX_STACK, GUEST_SKIN_MATRIX_STACK_BASE);
    game_guest_write_u32(sp + 0x98u, r->edi);
    game_guest_write_u32(sp + 0xa0u, r->eax);
    game_guest_write_u32(sp + 0x78u, 0u);
    if ((int32_t)r->eax > 0) {
        /* The strand pointer and count arguments are stepped in place. */
        do {
            cloth_strand_simulate(r, sp, entry);
            r->eax = game_guest_read_u32(entry + 8u) - 1u;
            r->edx = game_guest_read_u32(entry + 4u) + 0x7cu;
            game_guest_write_u32(entry + 8u, r->eax);
            game_guest_write_u32(entry + 4u, r->edx);
        } while ((int32_t)r->eax > 0);
        r->edi = game_guest_read_u32(sp + 0x98u);
        r->eax = game_guest_read_u32(sp + 0xa0u);
    }
    r->edx = game_guest_read_u32(GAME_GUEST_FIGHTER_RENDER_OPTIONS);
    r->edx = game_set_low8(r->edx >> 15, ~(r->edx >> 15));
    cloth_strands_draw(r, sp);

    /* POP EDI/ESI/EBX; MOV ESP,EBP; POP EBP; RET. */
    r->ebx = saved_ebx;
    r->esi = saved_esi;
    r->edi = saved_edi;
    r->ebp = saved_ebp;
    r->esp = entry + 4u;
}

RecompFunction recomp_fighter_cloth_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00051f20u: return fighter_cloth_strand_update;
    default: return NULL;
    }
}
