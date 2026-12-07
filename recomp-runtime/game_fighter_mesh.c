/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter strand skinning and vertex-chain work,
   0x4fd00-0x591a0. Each replacement keeps the lifted function's guest RAM
   writes, register results and float rounding, so rollback peers and SyncTest
   see the same state.

   Two passes are bound here. 0x4fd00 (fighter_vertex_chain_constrain) builds
   a mesh part's per-bone rest and current positions and writes three sets of
   constrained vertices through two locked ranges of its vertex buffer. 0x50510
   (fighter_strand_skin_chain) skins one strand: it builds a per-segment 4x4
   basis into g_matrix_current and writes the skinned vertices of each segment.

   Both are compiler output over overlapping stack temporaries, and a caller or
   a later pass reads the leftover stack, so the replacements rebuild the same
   frame at the same guest addresses instead of using host locals: the guest
   stack pointer is put at the depth the original's pushes reach before each
   call, and its callees spill where they always did.

   0x591a0 (fighter_strand_update) walks one fighter's 0x68-byte strand chains,
   its hair and cloth, from the per-fighter record at 0x80b7b8 + slot * 0xf994
   (count byte at record + 2, set up by fighter_render_task 0x5a740). Per
   chain it:

     - skips it when its segment count (node+0x00) is 0, or when it indexes
       bone matrix 0x80 while g_fighter_alt_matrix_draw (0x8503e4) is clear;
     - publishes the bone matrix (the bone forward palette at 0x850504 or the
       limb-axis table at 0x84a0c0 for indices from 0x80 up) through 0x283ea0
       into g_matrix_current (0xea6080);
     - when the chain has a root vertex (node+0x44), locks the fighter's
       vertex buffer (0x346190) at the 0x80 bias and copies the root position
       into node+0x14..0x1c;
     - transforms that root into the world position it keeps in its frame at
       +0x4c (0x2842c0), asks 0x26bb80 for this frame's world offset (a
       64-frame position history ring), scales it by node+0x3c into
       g_fighter_vertex_offset (0x8504f4..fc), rotates the chain axis with
       0x284370 into frame+0x5c and looks the floor height up with 0x146920,
       adding the guest's own 0.003 bias;
     - walks the 0x40-byte segments at node+0x48: each one is pulled towards
       its rest position plus the world offset, damped by node+0x10, minus
       last frame's move, gravity (node+0x08) takes 0.5 * it off the vertical
       step, node+0x0c bends it towards the rest pose, and the axis term
       (node+0x34 shrink per segment, node+0x38 softness) steers it; the step
       is capped at node+0x40, added to the segment direction, scaled to
       node+0x04 by 0x283b80, then 0x4bfe0 walks the attachment chain at
       node+0x4c and 0x4bde0 keeps the segment off the floor;
     - finally draws or skins the chain through 0x50510 when its leading id
       (at node+0x50) is -1 or -2, else through 0x50100, and repeats that for
       the alternate id set at node+0x64 with node+0x50..0x60 swapped in.

   0x591a0 is bound here too. At 0x594fd the original reads the segment
   reference direction via `movups xmm1,[eax]`: EAX is initialized to
   frame+0x5c (the rotated chain axis) before the segment loop, and at the
   bottom of each iteration (0x59675) `mov eax,ebx` points EAX at the previous
   segment's direction (segment+0x10), so segment 0 pulls toward the scaled
   chain axis and every later segment pulls toward its predecessor's direction.
   0x51f20 (fighter_cloth_strand_update) is bound in game_fighter_cloth.c,
   0x57550 (fighter_cloth_grid_update) in game_fighter_cloth_grid.c, the cloth
   distance, floor and twist helpers (0x4bb60, 0x4bde0, 0x4df20, 0x4ed80) and
   0x59c90 (fighter_rope_update) in game_fighter_rope.c, and the shared cloth
   collision (0x4ce80-0x4d920, 0x4f9a0, 0x4fb80) in game_cloth_collide.c. */
#include "game_decomp_abi.h"

/* Mesh-local guest addresses (shared addresses live in game_decomp_abi.h). */
enum {
    /* Skin-matrix stack base written into GAME_GAME_GUEST_SKIN_MATRIX_STACK at
       0x4fd18. The game reuses this same address as GAME_GUEST_CLOTH_ALWAYS_PULL
       (g_cloth_always_pull) in the cloth simulation routines. */
    GUEST_SKIN_MATRIX_BASE = 0x00850348u,
    /* Per-bone-slot rest positions, 16 bytes per slot (current positions share
       GAME_GUEST_CLOTH_ROOTS at 0x84a348). */
    GUEST_SKIN_REST = 0x0084d348u,
    /* Stage wind ring buffer (64 x 16-byte vec4 entries), head index, radial
       scale, disable flag and radial origin. */
    GUEST_WIND_RING = 0x00e5aa40u,
    GUEST_WIND_HEAD = 0x00e5ae44u,
    GUEST_WIND_SCALE = 0x00e5ae48u,
    GUEST_WIND_DISABLED = 0x00e5ae51u,
    GUEST_WIND_ORIGIN = 0x00879ce0u
};

/* Guest float constants these routines read from the folded .rdata pool: the
   1.0 in the last matrix lane at 0x3c1a44 and the 999.0 that ends a strand's
   position list at 0x3c2e54. They are constant data, so the values below are
   a cache of them. */
#define MESH_F32_ONE 1.0f
#define MESH_F32_STRAND_END 999.0f

/* One 0x68-byte strand of a fighter's render list. Only the fields these
   routines touch are named; a slot neither reads keeps its offset. */
typedef struct FighterStrand {
    uint8_t segment_count;    /* +0x00 segments in the chain, 0 skips the strand */
    uint8_t matrix_index;     /* +0x01 bone matrix; 0x80 selects the shared table */
    uint8_t kind;             /* +0x02 how the drawing pass poses the segments */
    uint8_t reserved_03;      /* +0x03 */
    float segment_length;     /* +0x04 length each segment is scaled to */
    float gravity;            /* +0x08 taken off the vertical displacement */
    float bend;               /* +0x0c how far the rest pose bends the chain */
    float chain_scale;        /* +0x10 scale of the running displacement */
    float root[3];            /* +0x14 root position, also a matrix translation */
    float reserved_20;        /* +0x20 */
    float axis[3];            /* +0x24 rest direction of the chain */
    float reserved_30;        /* +0x30 */
    float axis_scale;         /* +0x34 shrink applied to the axis per segment */
    float tip_softness;       /* +0x38 pull of a segment towards the axis */
    float offset_scale;       /* +0x3c scale of this frame's world offset */
    float max_segment;        /* +0x40 longest a segment may get */
    uint32_t root_vertex;     /* +0x44 byte offset of the root vertex, 0 = none */
    uint32_t segments;        /* +0x48 0x40-byte segment records */
    uint32_t constraints;     /* +0x4c attachment chain 0x4bfe0 walks */
    uint32_t id_list;         /* +0x50 {int16 root id; int16 object slot; ...} */
    uint32_t positions;       /* +0x54 one vec4 per segment, 999.0 ends it */
    uint32_t indices;         /* +0x58 vertex indices the skinning pass walks */
    uint32_t reserved_5c;     /* +0x5c */
    uint32_t chain;           /* +0x60 chain descriptor for 0x4fd00, 0 = none */
    uint32_t alternate_ids;   /* +0x64 second id set, drawn right after the first */
} FighterStrand;

/* One 0x40-byte segment: the rest position it is pulled towards, the direction
   the drawing pass reads, and the displacement and previous position the
   simulation carries between frames. */
typedef struct FighterStrandSegment {
    float source[4];      /* +0x00 rest position the segment is pulled from */
    float direction[4];   /* +0x10 direction the drawing pass reads */
    float offset[3];      /* +0x20 displacement added to the running position */
    float reserved_2c;    /* +0x2c */
    float previous[3];    /* +0x30 position the segment had last frame */
    float reserved_3c;    /* +0x3c */
} FighterStrandSegment;

/* The chain descriptor 0x4fd00 walks: a bone-slot count, then one pointer per
   pass. Each pointer holds the pass's records: the first is the slot's vertex
   index, and the rest are runs of vertex indices for the segment. */
typedef struct FighterMeshChain {
    uint16_t slot_count;   /* +0x00 bone slots; 16 bytes each in both tables */
    uint16_t reserved_02;  /* +0x02 */
    uint32_t index_list;   /* +0x04 u32 vertex indices of the position pass */
    uint32_t rest_list;    /* +0x08 {int16 slot; float xyz;} 0x14 each, -1 ends */
    uint32_t run_list;     /* +0x0c {(u32 count, u32 slot, u32 a, u32 b,
                                     u32 items[count]) ...} 0 ends */
    uint32_t group_list;   /* +0x10 {u32 count; u32 indices[count];}... */
    uint32_t normal_list;  /* +0x14 {u32 count; u32 indices[count];}... */
} FighterMeshChain;

/* A slot of a rebuilt guest frame. Every access has the width the original
   used, so whatever reads the leftover frame sees the same bytes. */
static uint32_t frame_u32(const uint8_t *frame, uint32_t offset)
{
    uint32_t value;

    memcpy(&value, frame + offset, sizeof value);
    return value;
}

static void frame_set_u32(uint8_t *frame, uint32_t offset, uint32_t value)
{
    memcpy(frame + offset, &value, sizeof value);
}

static void frame_set_f32(uint8_t *frame, uint32_t offset, float value)
{
    memcpy(frame + offset, &value, sizeof value);
}

static float frame_f32(const uint8_t *frame, uint32_t offset)
{
    float value;

    memcpy(&value, frame + offset, sizeof value);
    return value;
}

static void store_vec3(uint32_t address, const void *source)
{
    memcpy(game_guest_memory(address, 3u * sizeof(float)), source,
        3u * sizeof(float));
}

/* The strand's bone matrix: its segment axes use the inverse (world to
   bone) matrix, its root publish the forward (bone to world) one. */
static uint32_t strand_bone_matrix(uint32_t strand, bool inverse)
{
    return game_bone_matrix_select(game_guest_read_u8(strand + 1u), inverse, NULL);
}

/* The D3D object a strand's id list names: 0x80b7a4 points at the fighter's
   object table, and each object's vertex buffer handle sits at +0x24. */
static uint32_t strand_object(uint32_t slot)
{
    return game_guest_read_u32(game_guest_read_u32(GAME_GUEST_FIGHTER_OBJECTS) + (slot << 2));
}

/* Frame slots of 0x4fd00's 0x54-byte frame. */
enum {
    CHAIN_INDEX_LIST = 0x00,      /* u32 cursor into the position index list */
    CHAIN_RING = 0x04,            /* ring index of the two pointer tables */
    CHAIN_VERTEX_BUFFER = 0x08,   /* u32 handle of the part's vertex buffer */
    CHAIN_REST_TABLE = 0x0c,      /* u32[3] rest-position pointers */
    CHAIN_POSITION_TABLE = 0x18,  /* u32[3] position pointers */
    CHAIN_CROSS = 0x24,           /* vec3 accumulated twist correction */
    CHAIN_DELTA = 0x34            /* vec4[2] segment directions */
};

/* Frame slots of 0x50510's 0x15c-byte frame. */
enum {
    STRAND_OBJECT_SLOT = 0x00,   /* u32 object slot, from the id list */
    STRAND_COUNT = 0x04,         /* s32 segments left to skin */
    STRAND_POSITION = 0x08,      /* vec3 running position, matrix row 3 */
    STRAND_DIRECTION = 0x18,     /* vec4 segment direction, matrix row 1 */
    STRAND_AXES = 0x28,          /* u32 cursor into the rotated axis array */
    STRAND_SIDE = 0x2c,          /* vec4 segment side vector, matrix row 2 */
    STRAND_ROW0 = 0x3c,          /* vec4 matrix row 0 */
    STRAND_POINT = 0x4c,         /* vec4 skinned point of one segment */
    STRAND_ROTATED_AXES = 0x5c   /* vec4 per segment, 0x10 bytes each */
};

/* 0x0004fd00: cdecl (object slot address, FighterMeshChain *). Builds the
   part's per-bone rest and current positions, then writes three sets of
   vertices through two locked ranges of its vertex buffer. */
static void fighter_vertex_chain_constrain(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t object_slot = entry + 4u;
    const uint32_t chain = game_guest_read_u32(entry + 8u);
    const uint32_t frame_address = ((entry - 4u) & 0xfffffff0u) - 0x54u;
    uint8_t *frame = recomp_memory(frame_address, 0x54u);
    uint32_t count;
    uint32_t vertex_buffer;

    /* The original's prologue saves, at the addresses it leaves them. */
    *recomp_memory_u32(entry - 4u) = recomp_runtime.registers.ebp;
    *recomp_memory_u32(frame_address - 4u) = recomp_runtime.registers.ebx;
    *recomp_memory_u32(frame_address - 8u) = recomp_runtime.registers.esi;
    *recomp_memory_u32(frame_address - 0x0cu) = recomp_runtime.registers.edi;
    *recomp_memory_u32(GAME_GUEST_SKIN_MATRIX_STACK) = GUEST_SKIN_MATRIX_BASE;

    /* Bit 15 of the fighter's render options turns the whole pass off; the
       matrix stack pointer above is reset either way. */
    if ((game_guest_read_u32(GAME_GUEST_FIGHTER_RENDER_OPTIONS) & 0x8000u) != 0u ||
        chain == 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    frame_set_u32(frame, CHAIN_RING, 0u);
    count = game_guest_read_u16(chain);
    if (count == 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }

    /* Clear one 16-byte slot per bone, then read the listed rest positions:
       each record is a slot word and a float triple, 0x14 bytes, ending at
       slot 0xffff. */
    {
        uint32_t rest = game_guest_read_u32(chain + 8u);

        memset(recomp_memory(GUEST_SKIN_REST, (size_t)count << 4), 0,
            (size_t)count << 4);
        while (rest != 0u && game_guest_read_u16(rest) != 0xffffu) {
            store_vec3(GUEST_SKIN_REST + ((uint32_t)game_guest_read_u16(rest) << 4),
                recomp_memory(rest + 4u, 12u));
            rest += 0x14u;
        }
    }

    /* Lock the part's vertex buffer, then read the current position of every
       listed slot back out of it. */
    {
        const uint32_t arguments[2] = {
            game_guest_read_u32(game_guest_read_u32(object_slot) + 0x24u), 0x80u
        };

        frame_set_u32(frame, CHAIN_VERTEX_BUFFER, arguments[0]);
        frame_set_u32(frame, CHAIN_INDEX_LIST, game_guest_read_u32(chain + 4u));
        vertex_buffer = game_call_from(0x0004fdd2u, frame_address - 0x0cu, GAME_FN_VB_LOCK,
            0u, 0u, arguments, 2u);
    }
    /* The original reuses its own argument slot for that pointer. */
    *recomp_memory_u32(object_slot) = vertex_buffer;
    if ((int32_t)count > 0) {
        for (uint32_t slot = 0; slot < count; ++slot) {
            const uint32_t cursor = frame_u32(frame, CHAIN_INDEX_LIST);
            const uint32_t index = game_guest_read_u32(cursor);

            if (index != 0u) {
                store_vec3(GAME_GUEST_CLOTH_ROOTS + (slot << 4),
                    recomp_memory(vertex_buffer + index, 12u));
            }
            frame_set_u32(frame, CHAIN_INDEX_LIST, cursor + 4u);
        }
    }

    /* Walk the display list. A run starts with its element count. The first
       element of a run moves the ring onto two bone positions and its
       difference is the first segment direction; every further element is
       another segment whose direction is the difference against the ring's
       previous entry. A -1 element repeats the ring's newest entry. */
    {
        uint32_t cursor = game_guest_read_u32(chain + 0x0cu);
        uint32_t run = game_guest_read_u32(cursor);
        uint32_t toggle = 0u;
        uint32_t ring = 1u;

        cursor += 4u;
        frame_set_u32(frame, CHAIN_INDEX_LIST, run);
        while (run != 0u) {
            float current[4];
            float previous[4];
            uint32_t store_offset;

            if (game_guest_read_u32(cursor) == 0xffffffffu) {
                const uint32_t index = frame_u32(frame, CHAIN_RING);
                const uint32_t positions =
                    frame_u32(frame, CHAIN_POSITION_TABLE + (index << 2));

                cursor += 4u;
                ring = (ring + 1u) % 3u;
                game_guest_read_vec4(positions, current);
                frame_set_u32(frame, CHAIN_REST_TABLE + (ring << 2),
                    frame_u32(frame, CHAIN_REST_TABLE + (index << 2)));
                frame_set_u32(frame, CHAIN_POSITION_TABLE + (ring << 2),
                    positions);
                /* Read back after the copy, as the original does. */
                game_guest_read_vec4(frame_u32(frame,
                    CHAIN_POSITION_TABLE + (index << 2)), previous);
                store_offset = toggle << 4;
                toggle ^= 1u;
            } else {
                const uint32_t slot = game_guest_read_u32(cursor);
                const uint32_t start = game_guest_read_u32(cursor + 4u);
                const uint32_t end = game_guest_read_u32(cursor + 8u);
                const uint32_t start_address = GAME_GUEST_CLOTH_ROOTS +
                    (start << 4);
                const uint32_t end_address = GAME_GUEST_CLOTH_ROOTS +
                    (end << 4);

                /* slot, then the two bones this run interpolates between. */
                cursor += 12u;
                game_guest_read_vec4(start_address, previous);
                frame_set_u32(frame, CHAIN_POSITION_TABLE, start_address);
                frame_set_u32(frame, CHAIN_REST_TABLE,
                    GUEST_SKIN_REST + (start << 4));
                game_guest_read_vec4(end_address, current);
                frame_set_u32(frame, CHAIN_POSITION_TABLE + 4u, end_address);
                frame_set_u32(frame, CHAIN_REST_TABLE + 4u,
                    GUEST_SKIN_REST + (end << 4));
                store_offset = slot << 4;
                toggle = slot ^ 1u;
                ring = 1u;
            }
            run = frame_u32(frame, CHAIN_INDEX_LIST);
            for (int lane = 0; lane < 4; ++lane) {
                current[lane] = current[lane] - previous[lane];
            }
            game_guest_write_vec4(frame_address + CHAIN_DELTA + store_offset, current);
            if ((int32_t)run <= 0) {
                goto next_run;
            }

            frame_set_u32(frame, CHAIN_INDEX_LIST, run);
            for (;;) {
                const uint32_t index = game_guest_read_u32(cursor);
                const uint32_t positions =
                    GAME_GUEST_CLOTH_ROOTS + (index << 4);
                const uint32_t old_ring = ring;
                uint32_t arguments[3];
                uint32_t left;

                cursor += 4u;
                ring = (ring + 1u) % 3u;
                game_guest_read_vec4(positions, current);
                frame_set_u32(frame, CHAIN_RING, old_ring);
                frame_set_u32(frame, CHAIN_POSITION_TABLE + (ring << 2),
                    positions);
                frame_set_u32(frame, CHAIN_REST_TABLE + (ring << 2),
                    GUEST_SKIN_REST + (index << 4));
                game_guest_read_vec4(frame_u32(frame,
                    CHAIN_POSITION_TABLE + (old_ring << 2)), previous);
                for (int lane = 0; lane < 4; ++lane) {
                    current[lane] = current[lane] - previous[lane];
                }
                game_guest_write_vec4(frame_address + CHAIN_DELTA + (toggle << 4),
                    current);
                toggle ^= 1u;

                /* The twist correction is the cross product of the two ring
                   directions, spread over the three probed rest positions. */
                arguments[0] = frame_address + CHAIN_DELTA;
                arguments[1] = frame_address + CHAIN_DELTA + 0x10u;
                arguments[2] = frame_address + CHAIN_CROSS;
                (void)game_call_from(0x0004ff44u, frame_address - 0x0cu, GAME_FN_VEC3_CROSS,
                    0u, 0u, arguments, 3u);
                (void)game_call_from(0x0004ff50u, frame_address - 0x0cu, GAME_FN_VEC3_NORMALIZE,
                    frame_address + CHAIN_CROSS, 0u, NULL, 0u);
                for (uint32_t slot = 0; slot < 3u; ++slot) {
                    float *target = (float *)(void *)recomp_memory(
                        frame_u32(frame, CHAIN_REST_TABLE + (slot << 2)), 12u);

                    target[0] = target[0] + frame_f32(frame, CHAIN_CROSS);
                    target[1] = target[1] +
                        frame_f32(frame, CHAIN_CROSS + 4u);
                    target[2] = target[2] +
                        frame_f32(frame, CHAIN_CROSS + 8u);
                }
                left = frame_u32(frame, CHAIN_INDEX_LIST) - 1u;
                frame_set_u32(frame, CHAIN_INDEX_LIST, left);
                if (left == 0u) {
                    break;
                }
            }

        next_run:
            run = game_guest_read_u32(cursor);
            cursor += 4u;
            frame_set_u32(frame, CHAIN_INDEX_LIST, run);
        }
    }

    /* Second lock: normalise the rest positions in place and write them per
       listed slot, once for every vertex of the segment. */
    {
        const uint32_t arguments[2] = {
            frame_u32(frame, CHAIN_VERTEX_BUFFER), 0x20u
        };

        vertex_buffer = game_call_from(0x0005000du, frame_address - 0x0cu, GAME_FN_VB_LOCK,
            0u, 0u, arguments, 2u);
    }
    *recomp_memory_u32(object_slot) = vertex_buffer;
    if ((int32_t)count > 0) {
        uint32_t groups = game_guest_read_u32(chain + 0x10u);
        uint32_t slot_address = GUEST_SKIN_REST;
        uint32_t left = count;

        for (;;) {
            const uint32_t repeats = game_guest_read_u32(groups);

            groups += 4u;
            if (repeats != 0u) {
                (void)game_call_from(0x00050036u, frame_address - 0x0cu, GAME_FN_VEC3_NORMALIZE,
                    slot_address, 0u, NULL, 0u);
                for (int32_t repeat = 0; repeat < (int32_t)repeats; ++repeat) {
                    store_vec3(vertex_buffer + game_guest_read_u32(groups),
                        recomp_memory(slot_address, 12u));
                    groups += 4u;
                }
            }
            slot_address += 0x10u;
            left = left - 1u;
            frame_set_u32(frame, CHAIN_RING, left);
            if (left == 0u) {
                break;
            }
        }
        frame_set_u32(frame, CHAIN_RING, 0u);
    }

    /* Last pass: the same rest positions, negated, written per listed slot. */
    {
        uint32_t groups = game_guest_read_u32(chain + 0x14u);
        uint32_t left = count;
        uint32_t slot_address = GUEST_SKIN_REST;

        if (groups == 0u || (int32_t)count <= 0) {
            kernel_return_caller_cleanup(0u);
            return;
        }
        frame_set_u32(frame, CHAIN_INDEX_LIST, left);
        while (left != 0u) {
            const uint32_t repeats = game_guest_read_u32(groups);
            float *source = (float *)(void *)recomp_memory(slot_address, 12u);

            groups += 4u;
            if (repeats != 0u) {
                source[0] = 0.0f - source[0];
                source[1] = 0.0f - source[1];
                source[2] = 0.0f - source[2];
                for (int32_t repeat = 0; repeat < (int32_t)repeats; ++repeat) {
                    store_vec3(vertex_buffer + game_guest_read_u32(groups),
                        recomp_memory(slot_address, 12u));
                    groups += 4u;
                }
            }
            slot_address += 0x10u;
            left = left - 1u;
            frame_set_u32(frame, CHAIN_INDEX_LIST, left);
        }
    }
    kernel_return_caller_cleanup(0u);
}

/* 0x00050510: cdecl (FighterStrand *). Skins one strand node from the bone
   palette: builds a per-segment 4x4 basis into g_matrix_current, then writes
   the skinned vertices of each segment into the locked vertex-buffer range. */
static void fighter_strand_skin_chain(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t strand = game_guest_read_u32(entry + 4u);
    const uint32_t frame_address = entry - 0x15cu;
    const uint32_t stack = frame_address - 0x10u;
    uint8_t *frame = recomp_memory(frame_address, 0x15cu);
    uint32_t id_list;
    uint32_t object;
    uint32_t vertex_buffer;
    int32_t segments;

    /* Bit 15 of the fighter's render options returns before the original
       pushes anything. */
    if ((game_guest_read_u32(GAME_GUEST_FIGHTER_RENDER_OPTIONS) & 0x8000u) != 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    *recomp_memory_u32(frame_address - 0x04u) = recomp_runtime.registers.ebx;
    *recomp_memory_u32(frame_address - 0x08u) = recomp_runtime.registers.esi;

    /* {int16 root id; int16 object slot; ...}: the slot picks the fighter's
       D3D object, whose +0x24 is the vertex buffer of this part. */
    id_list = game_guest_read_u32(strand + 0x50u);
    frame_set_u32(frame, STRAND_OBJECT_SLOT, game_guest_read_u16(id_list + 2u));

    object = strand_object(frame_u32(frame, STRAND_OBJECT_SLOT));
    vertex_buffer = game_guest_read_u32(object + 0x24u);
    segments = game_guest_read_u8(strand);

    if (game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED) == 0u) {
        /* Publish the strand's bone matrix and rotate every segment's rest
           axis by it, 16 bytes per rotated axis. */
        uint32_t source;
        uint32_t target;

        *recomp_memory_u32(frame_address - 0x0cu) = recomp_runtime.registers.ebp;
        *recomp_memory_u32(frame_address - 0x10u) = recomp_runtime.registers.edi;
        (void)game_call_from(0x00050575u, stack, GAME_FN_MATRIX_LOAD,
            strand_bone_matrix(strand, true), 0u, NULL, 0u);
        source = game_guest_read_u32(strand + 0x48u) + 0x10u;
        target = frame_address + STRAND_ROTATED_AXES;
        for (int32_t segment = segments; segment > 0; --segment) {
            (void)game_call_from(0x00050599u, stack,
                GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO, source, target, NULL, 0u);
            target += 0x10u;
            source += 0x40u;
        }

        /* The leading id -2 starts the chain at the root position; any other
           id starts it at the origin. */
        if (game_guest_read_u16(id_list) == 0xfffeu) {
            frame_set_f32(frame, STRAND_POSITION, game_guest_read_f32(strand + 0x14u));
            frame_set_f32(frame, STRAND_POSITION + 4u,
                game_guest_read_f32(strand + 0x18u));
            frame_set_f32(frame, STRAND_POSITION + 8u,
                game_guest_read_f32(strand + 0x1cu));
        } else {
            frame_set_f32(frame, STRAND_POSITION, 0.0f);
            frame_set_f32(frame, STRAND_POSITION + 4u, 0.0f);
            frame_set_f32(frame, STRAND_POSITION + 8u, 0.0f);
        }

        /* Lock 0x20 bytes of the vertex buffer for the skinned vertices. */
        {
            const uint32_t arguments[2] = { vertex_buffer, 0x20u };

            frame_set_u32(frame, STRAND_AXES,
                frame_address + STRAND_ROTATED_AXES);
            vertex_buffer = game_call_from(0x00050603u, stack, GAME_FN_VB_LOCK, 0u, 0u,
                arguments, 2u);
        }
        frame_set_u32(frame, STRAND_COUNT, (uint32_t)segments);
        if (segments > 0) {
            uint32_t positions = game_guest_read_u32(strand + 0x54u);
            uint32_t indices = game_guest_read_u32(strand + 0x58u);
            int32_t remaining = segments;

            frame_set_f32(frame, STRAND_ROW0 + 0x0cu, 0.0f);
            while (remaining > 0) {
                const uint32_t axis_address = frame_u32(frame, STRAND_AXES);
                float direction[4];
                uint32_t arguments[2];

                /* The running position takes this segment's rest axis. */
                frame_set_f32(frame, STRAND_POSITION,
                    game_guest_read_f32(axis_address) +
                        frame_f32(frame, STRAND_POSITION));
                frame_set_f32(frame, STRAND_POSITION + 4u,
                    game_guest_read_f32(axis_address + 4u) +
                        frame_f32(frame, STRAND_POSITION + 4u));
                frame_set_f32(frame, STRAND_POSITION + 8u,
                    game_guest_read_f32(axis_address + 8u) +
                        frame_f32(frame, STRAND_POSITION + 8u));

                /* The segment direction is the next rest axis minus this one,
                   except on the last segment, which uses its own axis. */
                direction[0] = game_guest_read_f32(axis_address);
                if (remaining == 1) {
                    direction[1] = game_guest_read_f32(axis_address + 4u);
                    direction[2] = game_guest_read_f32(axis_address + 8u);
                } else {
                    direction[0] = direction[0] +
                        game_guest_read_f32(axis_address + 0x10u);
                    direction[1] = game_guest_read_f32(axis_address + 4u) +
                        game_guest_read_f32(axis_address + 0x14u);
                    direction[2] = game_guest_read_f32(axis_address + 8u) +
                        game_guest_read_f32(axis_address + 0x18u);
                    frame_set_u32(frame, STRAND_AXES, axis_address + 0x10u);
                }
                direction[3] = 0.0f;
                memcpy(frame + STRAND_DIRECTION, direction,
                    sizeof direction);

                /* Scale it to unit length: 0x283b80 is given the -1.0 the
                   original pushes, so the direction points back along the
                   chain. */
                arguments[0] = frame_address + STRAND_DIRECTION;
                arguments[1] = 0xbf800000u;
                (void)game_call_from(0x000506b8u, stack, GAME_FN_VEC3_SET_LENGTH, 0u, 0u, arguments,
                    2u);

                /* The side vector of the segment is (0, -z, y) of the
                   direction, normalised; the cross product of the two is the
                   first row, so the three make up a basis. Each lane keeps the
                   original's arithmetic, zero products included, because the
                   sign of a zero result is visible in the matrix. */
                frame_set_f32(frame, STRAND_SIDE,
                    frame_f32(frame, STRAND_DIRECTION + 8u) * 0.0f -
                        frame_f32(frame, STRAND_DIRECTION + 4u) * 0.0f);
                frame_set_f32(frame, STRAND_SIDE + 4u,
                    0.0f - frame_f32(frame, STRAND_DIRECTION + 8u));
                frame_set_f32(frame, STRAND_SIDE + 8u,
                    frame_f32(frame, STRAND_DIRECTION + 4u) -
                        frame_f32(frame, STRAND_DIRECTION) * 0.0f);
                (void)game_call_from(0x0005070cu, stack, GAME_FN_VEC3_NORMALIZE,
                    frame_address + STRAND_SIDE, 0u, NULL, 0u);
                frame_set_f32(frame, STRAND_SIDE + 0x0cu, 0.0f);
                {
                    const float side_x = frame_f32(frame, STRAND_SIDE);
                    const float side_y = frame_f32(frame, STRAND_SIDE + 4u);
                    const float side_z = frame_f32(frame, STRAND_SIDE + 8u);
                    const float axis_x = frame_f32(frame, STRAND_DIRECTION);
                    const float axis_y = frame_f32(frame,
                        STRAND_DIRECTION + 4u);
                    const float axis_z = frame_f32(frame,
                        STRAND_DIRECTION + 8u);

                    frame_set_f32(frame, STRAND_ROW0,
                        side_z * axis_y - side_y * axis_z);
                    frame_set_f32(frame, STRAND_ROW0 + 4u,
                        side_x * axis_z - side_z * axis_x);
                    frame_set_f32(frame, STRAND_ROW0 + 8u,
                        side_y * axis_x - side_x * axis_y);
                }
                frame_set_f32(frame, STRAND_ROW0 + 0x0cu, 0.0f);

                /* Publish the basis; row 3 is the running position with a
                   constant 1 in the last lane. */
                {
                    float *matrix = (float *)(void *)recomp_memory(
                        RECOMP_GAME_MATRIX_CURRENT, 16u * sizeof(float));

                    memcpy(matrix, frame + STRAND_ROW0, 16u);
                    memcpy(matrix + 4, frame + STRAND_DIRECTION, 16u);
                    memcpy(matrix + 8, frame + STRAND_SIDE, 16u);
                    for (int lane = 0; lane < 3; ++lane) {
                        matrix[12 + lane] = frame_f32(frame, STRAND_POSITION +
                            (uint32_t)lane * 4u);
                    }
                    matrix[15] = MESH_F32_ONE;
                }

                /* Skin this segment's vertices until the position list
                   reaches its 999.0 terminator. An index with bit 0 set is
                   written at index & ~1 and the run continues; a -1 index
                   writes nothing. */
                if (game_guest_read_f32(positions) != MESH_F32_STRAND_END) {
                    for (;;) {
                        uint32_t index = game_guest_read_u32(indices);

                        indices += 4u;
                        if (index != 0xffffffffu) {
                            (void)game_call_from(0x0005084au, stack, GAME_FN_MATRIX_TRANSFORM_POINT,
                                positions, frame_address + STRAND_POINT,
                                NULL, 0u);
                            if ((index & 1u) != 0u) {
                                do {
                                    store_vec3(vertex_buffer + (index & ~1u),
                                        frame + STRAND_POINT);
                                    index = game_guest_read_u32(indices);
                                    indices += 4u;
                                } while ((index & 1u) != 0u);
                            }
                            store_vec3(vertex_buffer + index,
                                frame + STRAND_POINT);
                        }
                        positions += 0x10u;
                        if (game_guest_read_f32(positions) == MESH_F32_STRAND_END) {
                            break;
                        }
                    }
                }
                positions += 0x10u;
                --remaining;
                frame_set_u32(frame, STRAND_COUNT, (uint32_t)remaining);
            }
        }
    }

    /* A secondary chain of the strand, constrained into the same buffer. */
    {
        const uint32_t chain = game_guest_read_u32(strand + 0x60u);

        if (chain != 0u) {
            const uint32_t arguments[2] = { object, chain };

            (void)game_call_from(0x000508d8u, frame_address - 0x08u,
                GAME_FN_CHAIN_CONSTRAIN, 0u, 0u,
                arguments, 2u);
        }
    }

    /* A leading id of -1 publishes the root matrix, moves it by the root
       position and lets the object update itself. */
    if (game_guest_read_u16(game_guest_read_u32(strand + 0x50u)) == 0xffffu) {
        (void)game_call_from(0x0005091bu, frame_address - 0x08u, GAME_FN_MATRIX_LOAD,
            strand_bone_matrix(strand, false), 0u, NULL, 0u);
        (void)game_call_from(0x00050923u, frame_address - 0x08u, GAME_FN_MATRIX_TRANSLATE_VEC3,
            strand + 0x14u, 0u, NULL, 0u);
        (void)game_call_from(0x0005092au, frame_address - 0x08u, GAME_FN_MODEL_DRAW, object, 0u,
            NULL, 0u);
    }
    kernel_return_caller_cleanup(0u);
}

/* 0x000591a0: cdecl (FighterStrand *strands, int32_t count). Simulates and
   skins/draws one fighter's strand chains (hair, ribbons, accessories).
   Rebuilds the original 0x90-byte aligned frame and calls callees at the exact
   guest stack depth, keeping all float rounding and guest RAM writes exact. */
static void fighter_strand_update(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint32_t strand = game_guest_read_u32(entry + 4u);
    const int32_t count = (int32_t)game_guest_read_u32(entry + 8u);
    const uint32_t base = ((entry - 4u) & 0xfffffff0u) - 0x90u;
    uint8_t *const frame = game_guest_memory(base, 0x90u);
    uint32_t ring_idx = 0u;

    *recomp_memory_u32(entry - 4u) = recomp_runtime.registers.ebp;
    frame_set_u32(frame, 0x08u, recomp_runtime.registers.ebx);
    frame_set_u32(frame, 0x04u, recomp_runtime.registers.esi);
    frame_set_u32(frame, 0x00u, recomp_runtime.registers.edi);
    frame_set_u32(frame, 0x20u, 0u);

    if (count <= 0) {
        kernel_return_caller_cleanup((uint32_t)count);
        return;
    }

    frame_set_u32(frame, 0x2cu, (uint32_t)count);
    for (int32_t remaining = count; remaining > 0; --remaining, strand += 0x68u) {
        const uint8_t seg_count = game_guest_read_u8(strand);
        const uint8_t matrix_idx = game_guest_read_u8(strand + 1u);

        if (seg_count == 0u) {
            frame_set_u32(frame, 0x2cu, (uint32_t)(remaining - 1));
            continue;
        }
        if (matrix_idx == 0x80u && game_guest_read_u8(GAME_GUEST_ALT_MATRIX_DRAW) == 0u) {
            frame_set_u32(frame, 0x2cu, (uint32_t)(remaining - 1));
            continue;
        }

        if (game_guest_read_u8(strand + 2u) != 0u &&
            game_guest_read_u8(GAME_GUEST_TASKS_SUSPENDED) == 0u) {
            const uint32_t root_vertex = game_guest_read_u32(strand + 0x44u);
            float offset_scale;
            float floor_height;
            float tip_softness;
            float chain_scale;
            float seg_len;
            uint32_t seg_ptr;
            uint32_t ref_dir_addr;

            (void)game_call_from(0x00059230u, base, GAME_FN_MATRIX_LOAD,
                strand_bone_matrix(strand, false), 0u, NULL, 0u);

            if (root_vertex != 0u) {
                const uint32_t obj = strand_object(game_guest_read_u8(strand + 3u));
                const uint32_t lock_args[2] = { game_guest_read_u32(obj + 0x24u), 0x80u };
                const uint32_t locked = game_call_from(0x00059252u, base,
                    GAME_FN_VB_LOCK, 0u, 0u, lock_args, 2u);

                store_vec3(strand + 0x14u, game_guest_memory(locked + root_vertex, 12u));
            }

            (void)game_call_from(0x00059277u, base, GAME_FN_MATRIX_TRANSFORM_POINT,
                strand + 0x14u, base + 0x4cu, NULL, 0u);

            {
                const uint32_t hist_args[3] = {
                    GAME_GUEST_VERTEX_OFFSET, ring_idx, base + 0x4cu
                };
                float voff[3];

                (void)game_call_from(0x00059287u, base, GAME_FN_WIND_SAMPLE,
                    0u, 0u, hist_args, 3u);
                offset_scale = game_guest_read_f32(strand + 0x3cu);
                memcpy(voff, game_guest_memory(GAME_GUEST_VERTEX_OFFSET, sizeof voff), sizeof voff);
                voff[0] = offset_scale * voff[0];
                voff[1] = offset_scale * voff[1];
                voff[2] = offset_scale * voff[2];
                memcpy(game_guest_memory(GAME_GUEST_VERTEX_OFFSET, sizeof voff), voff, sizeof voff);
            }

            ring_idx = (ring_idx + 3u) & 7u;
            frame_set_u32(frame, 0x20u, ring_idx);

            (void)game_call_from(0x000592dbu, base, GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO,
                strand + 0x24u, base + 0x5cu, NULL, 0u);

            {
                const uint32_t ground_args[3] = {
                    GAME_GUEST_STAGE_GROUND,
                    frame_u32(frame, 0x4cu),
                    frame_u32(frame, 0x54u)
                };
                uint32_t top;
                double ground;

                (void)game_call_from(0x000592efu, base, GAME_FN_GROUND_HEIGHT,
                    0u, 0u, ground_args, 3u);
                top = recomp_runtime.fpu_top;
                ground = recomp_runtime.fpu_stack[top];
                recomp_runtime.fpu_top = (top + 1u) & 7u;
                /* 0x003c2e88 = 0x3b449ba6 (0.003f). */
                floor_height = (float)game_x87_round(ground + (double)0.003f);
                frame_set_f32(frame, 0x38u, floor_height);
            }

            tip_softness = game_guest_read_f32(strand + 0x38u);
            chain_scale = game_guest_read_f32(strand + 0x10u);
            seg_len = game_guest_read_f32(strand + 0x04u);
            seg_ptr = game_guest_read_u32(strand + 0x48u);
            frame_set_f32(frame, 0x30u, tip_softness);
            frame_set_f32(frame, 0x34u, chain_scale);
            frame_set_f32(frame, 0x18u, seg_len);
            frame_set_u32(frame, 0x1cu, seg_ptr);

            ref_dir_addr = base + 0x5cu;
            frame_set_u32(frame, 0x28u, (uint32_t)seg_count);

            {
                const float gravity_half = game_guest_read_f32(strand + 0x08u) * 0.5f;
                const float bend = game_guest_read_f32(strand + 0x0cu);
                const float axis_scale = game_guest_read_f32(strand + 0x34u);
                const float max_seg = game_guest_read_f32(strand + 0x40u);
                const uint32_t constraints = game_guest_read_u32(strand + 0x4cu);
                float voff[3];

                memcpy(voff, game_guest_memory(GAME_GUEST_VERTEX_OFFSET, sizeof voff), sizeof voff);

                for (int32_t seg_rem = (int32_t)seg_count; seg_rem > 0; --seg_rem) {
                    FighterStrandSegment seg;
                    float root_world[4];
                    float work[4];
                    float axis_world[3];
                    float ref_dir[4];
                    float pull[4];
                    float step_x, step_y, step_z;
                    float step_len;

                    memcpy(&seg, game_guest_memory(seg_ptr, sizeof seg), sizeof seg);
                    memcpy(root_world, frame + 0x4cu, sizeof root_world);

                    for (unsigned lane = 0u; lane < 4u; ++lane) {
                        work[lane] = seg.source[lane] - root_world[lane];
                    }
                    work[0] = work[0] + voff[0];
                    work[1] = work[1] + voff[1];
                    work[2] = work[2] + voff[2];

                    seg.offset[0] = ((seg.offset[0] + work[0]) - seg.previous[0]) * chain_scale;
                    seg.offset[1] = ((seg.offset[1] + work[1]) - seg.previous[1]) * chain_scale;
                    seg.offset[2] = chain_scale * ((work[2] + seg.offset[2]) - seg.previous[2]);

                    seg.previous[0] = work[0];
                    seg.previous[1] = work[1];
                    seg.previous[2] = work[2];

                    seg.offset[1] = seg.offset[1] - gravity_half;

                    work[0] = bend * work[0];
                    work[1] = work[1] * bend;
                    work[2] = work[2] * bend;

                    memcpy(axis_world, frame + 0x5cu, sizeof axis_world);
                    step_x = axis_world[0] + (seg.offset[0] + work[0]);
                    step_y = axis_world[1] + (seg.offset[1] + work[1]);
                    step_z = axis_world[2] + (work[2] + seg.offset[2]);

                    /* Axis shrinks before ref_dir is read (segment 0 reads frame+0x5c). */
                    frame_set_f32(frame, 0x5cu, axis_world[0] * axis_scale);
                    frame_set_f32(frame, 0x60u, axis_world[1] * axis_scale);
                    frame_set_f32(frame, 0x64u, axis_world[2] * axis_scale);

                    game_guest_read_vec4(ref_dir_addr, ref_dir);
                    for (unsigned lane = 0u; lane < 4u; ++lane) {
                        pull[lane] = ref_dir[lane] - seg.direction[lane];
                    }
                    pull[0] = pull[0] * tip_softness;
                    pull[1] = pull[1] * tip_softness;
                    pull[2] = pull[2] * tip_softness;
                    memcpy(frame + 0x6cu, pull, sizeof pull);

                    work[0] = pull[0] + step_x;
                    work[1] = pull[1] + step_y;
                    work[2] = pull[2] + step_z;
                    memcpy(frame + 0x3cu, work, sizeof work);

                    /* 0x00283b20: vec3 length via exact recomp_rsqrtss sqrt. */
                    step_len = game_sqrt_refined(
                        (work[0] * work[0] + work[1] * work[1]) + work[2] * work[2]);
                    frame_set_f32(frame, 0x24u, step_len);
                    if (step_len > max_seg) {
                        const float ratio = max_seg / step_len;

                        work[0] = ratio * work[0];
                        work[1] = work[1] * ratio;
                        work[2] = work[2] * ratio;
                        frame_set_f32(frame, 0x3cu, work[0]);
                        frame_set_f32(frame, 0x40u, work[1]);
                        frame_set_f32(frame, 0x44u, work[2]);
                    }

                    seg.direction[0] = seg.direction[0] + work[0];
                    seg.direction[1] = work[1] + seg.direction[1];
                    seg.direction[2] = work[2] + seg.direction[2];
                    memcpy(game_guest_memory(seg_ptr, sizeof seg), &seg, sizeof seg);

                    /* Batched cdecl calls at base, base-8, base-24 as original emits. */
                    {
                        const uint32_t dir_addr = seg_ptr + 0x10u;
                        const uint32_t len_bits = frame_u32(frame, 0x18u);
                        const uint32_t scale_args[2] = { dir_addr, len_bits };
                        const uint32_t constr_args[4] = {
                            constraints, len_bits, base + 0x4cu, dir_addr
                        };
                        const uint32_t floor_args[4] = {
                            dir_addr, frame_u32(frame, 0x50u),
                            frame_u32(frame, 0x38u), len_bits
                        };

                        (void)game_call_from(0x000595eeu, base, GAME_FN_VEC3_SET_LENGTH,
                            0u, 0u, scale_args, 2u);
                        (void)game_call_from(0x00059602u, base - 8u, GAME_FN_POSE_CONSTRAINTS,
                            0u, 0u, constr_args, 4u);
                        (void)game_call_from(0x00059617u, base - 0x18u, GAME_FN_FLOOR_CLAMP,
                            0u, 0u, floor_args, 4u);

                        memcpy(root_world, frame + 0x4cu, 3u * sizeof(float));
                        store_vec3(seg_ptr, root_world);

                        {
                            float dir_after[3];

                            memcpy(dir_after, game_guest_memory(dir_addr, sizeof dir_after),
                                sizeof dir_after);
                            frame_set_f32(frame, 0x4cu, dir_after[0] + root_world[0]);
                            frame_set_f32(frame, 0x50u, root_world[1] + dir_after[1]);
                            frame_set_f32(frame, 0x54u, root_world[2] + dir_after[2]);
                        }

                        ref_dir_addr = dir_addr;
                    }

                    seg_ptr += 0x40u;
                    frame_set_u32(frame, 0x1cu, seg_ptr);
                    frame_set_u32(frame, 0x28u, (uint32_t)(seg_rem - 1));
                }
            }
        }

        /* Draw / skin the primary id list. */
        {
            const uint16_t id = game_guest_read_u16(game_guest_read_u32(strand + 0x50u));
            const uint32_t arg = strand;

            if (id == 0xffffu || id == 0xfffeu) {
                (void)game_call_from(0x000596a1u, base, 0x00050510u, 0u, 0u, &arg, 1u);
            } else {
                (void)game_call_from(0x00059699u, base, 0x00050100u, 0u, 0u, &arg, 1u);
            }
        }

        /* Draw / skin the alternate id list if present, preserving strand+0x50..0x60. */
        {
            const uint32_t alt = game_guest_read_u32(strand + 0x64u);

            if (alt != 0u) {
                uint32_t saved_ids[5];
                uint32_t alt_ids[5];
                uint16_t id;
                const uint32_t arg = strand;

                memcpy(saved_ids, game_guest_memory(strand + 0x50u, sizeof saved_ids),
                    sizeof saved_ids);
                frame_set_u32(frame, 0x84u, saved_ids[2]);
                frame_set_u32(frame, 0x88u, saved_ids[3]);
                frame_set_u32(frame, 0x8cu, saved_ids[4]);

                memcpy(alt_ids, game_guest_memory(alt, sizeof alt_ids), sizeof alt_ids);
                memcpy(game_guest_memory(strand + 0x50u, sizeof alt_ids), alt_ids,
                    sizeof alt_ids);

                id = game_guest_read_u16(alt_ids[0]);
                if (id == 0xffffu || id == 0xfffeu) {
                    (void)game_call_from(0x00059710u, base, 0x00050510u, 0u, 0u, &arg, 1u);
                } else {
                    (void)game_call_from(0x00059708u, base, 0x00050100u, 0u, 0u, &arg, 1u);
                }

                memcpy(game_guest_memory(strand + 0x50u, sizeof saved_ids), saved_ids,
                    sizeof saved_ids);
            }
        }

        frame_set_u32(frame, 0x2cu, (uint32_t)(remaining - 1));
    }

    kernel_return_caller_cleanup(0u);
}

/* 0x0026b640: radial wind impulse scaled by distance from GUEST_WIND_ORIGIN. */
static void wind_scale_by_distance_body(uint32_t pos_addr, float out[3])
{
    float scale;

    memcpy(&scale, game_guest_memory(GUEST_WIND_SCALE, sizeof scale), sizeof scale);
    /* 0x26b64e: UCOMISS scale, 0.0f; LAHF; TEST AH,0x44; JNP zero_out
       (jumps iff ordered equal to 0.0f). */
    if (scale == 0.0f || pos_addr == 0u) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 0.0f;
        return;
    }

    {
        float pos[3];
        float origin[3];
        float dx, dy, dz;
        float dist;
        float factor;

        memcpy(pos, game_guest_memory(pos_addr, sizeof pos), sizeof pos);
        memcpy(origin, game_guest_memory(GUEST_WIND_ORIGIN, sizeof origin), sizeof origin);
        dz = pos[2] - origin[2];
        dy = pos[1] - origin[1];
        dx = pos[0] - origin[0];
        dist = game_sqrt_refined((dz * dz + dy * dy) + dx * dx);

        memcpy(&factor, game_guest_memory(GUEST_WIND_SCALE, sizeof factor), sizeof factor);
        if (!(dist == 0.0f)) {
            factor = factor / dist;
        }
        out[0] = factor * dx;
        out[1] = factor * dy;
        out[2] = factor * dz;
    }
}

static void wind_scale_by_distance(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t pos_addr = game_guest_read_u32(entry_esp + 4u);
    const uint32_t out_addr = game_guest_read_u32(entry_esp + 8u);
    float out[3];

    wind_scale_by_distance_body(pos_addr, out);
    store_vec3(out_addr, out);
    kernel_return_caller_cleanup(out_addr);
}

/* 0x0026bb80: radial wind plus a delayed sample from the 64-entry ring. */
static void wind_add_delayed_sample_body(float out[3], uint32_t delay, uint32_t pos_addr)
{
    if (*game_guest_memory(GUEST_WIND_DISABLED, 1u) != 0u) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 0.0f;
        return;
    }

    wind_scale_by_distance_body(pos_addr, out);
    {
        const uint32_t head = game_guest_read_u32(GUEST_WIND_HEAD);
        const uint32_t idx = (head - delay - 1u) & 0x3fu;
        float sample[3];

        memcpy(sample, game_guest_memory(GUEST_WIND_RING + (idx << 4), sizeof sample),
            sizeof sample);
        out[0] = sample[0] + out[0];
        out[1] = sample[1] + out[1];
        out[2] = sample[2] + out[2];
    }
}

static void wind_add_delayed_sample(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t out_addr = game_guest_read_u32(entry_esp + 4u);
    const uint32_t delay = game_guest_read_u32(entry_esp + 8u);
    const uint32_t pos_addr = game_guest_read_u32(entry_esp + 12u);
    float out[3];

    wind_add_delayed_sample_body(out, delay, pos_addr);
    store_vec3(out_addr, out);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x0004ba70: pull `p` back onto the sphere of radius `max_dist` around
   `anchor` when distance(p, anchor) > max_dist. */
static void vec3_clamp_distance_body(float p[3], const float anchor[3], float max_dist)
{
    const float dz = p[2] - anchor[2];
    const float dy = p[1] - anchor[1];
    const float dx = p[0] - anchor[0];
    const float dist = game_sqrt_refined((dz * dz + dy * dy) + dx * dx);

    /* 0x4bae1: FCOMIP dist, max_dist; JBE done -> enters iff dist > max_dist. */
    if (dist > max_dist) {
        const float denom = dist == 0.0f ? 1.0f : dist;
        const float ratio = (denom - max_dist) / denom;

        p[0] = p[0] - (ratio * dx);
        p[1] = p[1] - (ratio * dy);
        p[2] = p[2] - (ratio * dz);
    }
}

static void vec3_clamp_distance(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t p_addr = game_guest_read_u32(entry_esp + 4u);
    const uint32_t anchor_addr = game_guest_read_u32(entry_esp + 8u);
    float max_dist;
    float p[3];
    float anchor[3];

    memcpy(&max_dist, game_guest_memory(entry_esp + 12u, sizeof max_dist), sizeof max_dist);
    memcpy(p, game_guest_memory(p_addr, sizeof p), sizeof p);
    memcpy(anchor, game_guest_memory(anchor_addr, sizeof anchor), sizeof anchor);
    vec3_clamp_distance_body(p, anchor, max_dist);
    store_vec3(p_addr, p);
    kernel_return_caller_cleanup(anchor_addr);
}

/* 0x00059970: spring-mass-wind cloth ribbon solver. Updates each 0x40-byte
   node against its bone-transformed rest position, clamps to the per-ribbon
   or per-node radius, copies vertices via 0x56850/0x56910, and constrains via
   0x4fd00 (fighter_vertex_chain_constrain). */
static void fighter_cloth_ribbon_update(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t ribbon = game_guest_read_u32(entry_esp + 4u);
    const uint32_t base = ((entry_esp - 4u) & 0xfffffff0u) - 0x80u;
    const uint16_t count = game_guest_read_u16(ribbon);
    uint32_t cfg;
    uint32_t radii_ptr;
    uint8_t bone_idx;
    uint32_t mat_addr;
    float mat[16];
    uint32_t rest_ptr;
    uint32_t node_ptr;
    float gravity;
    float spring;
    float damp;
    float wind_scale;
    float restore;
    float default_radius;
    uint32_t delay = 0u;
    uint8_t *frame;

    if (count == 0u) {
        kernel_return_caller_cleanup(recomp_runtime.registers.eax);
        return;
    }

    cfg = game_guest_read_u32(ribbon + 4u);
    radii_ptr = game_guest_read_u32(cfg + 0x2cu);
    if (*game_guest_memory(GAME_GUEST_TASKS_SUSPENDED, 1u) != 0u) {
        kernel_return_caller_cleanup(
            (recomp_runtime.registers.eax & 0xffffff00u) |
            (uint32_t)*game_guest_memory(GAME_GUEST_TASKS_SUSPENDED, 1u));
        return;
    }

    bone_idx = *game_guest_memory(cfg, 1u);
    mat_addr = game_bone_matrix_select(bone_idx, false, NULL);
    memcpy(mat, game_guest_memory(mat_addr, sizeof mat), sizeof mat);
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof mat), mat, sizeof mat);

    frame = game_guest_memory(base, 0x80u);
    rest_ptr = game_guest_read_u32(cfg + 0x1cu);
    node_ptr = game_guest_read_u32(ribbon + 8u);
    memcpy(&gravity, game_guest_memory(cfg + 0x04u, 4u), 4u);
    memcpy(&spring, game_guest_memory(cfg + 0x08u, 4u), 4u);
    memcpy(&damp, game_guest_memory(cfg + 0x0cu, 4u), 4u);
    memcpy(&wind_scale, game_guest_memory(cfg + 0x10u, 4u), 4u);
    memcpy(&restore, game_guest_memory(cfg + 0x14u, 4u), 4u);
    memcpy(&default_radius, game_guest_memory(cfg + 0x18u, 4u), 4u);

    for (unsigned i = 0u; i < (unsigned)count; ++i, rest_ptr += 0x10u, node_ptr += 0x40u) {
        float rest_in[3];
        float world_rest[4];
        float pos[4];
        float old_pos[4];
        float prev_disp[4];
        float vel[4];
        float wind[3];
        float target[4];
        float diff[3];
        float vstep[3];
        float radius;

        memcpy(rest_in, game_guest_memory(rest_ptr, sizeof rest_in), sizeof rest_in);
        for (unsigned lane = 0u; lane < 4u; ++lane) {
            world_rest[lane] =
                (mat[lane] * rest_in[0] + mat[4u + lane] * rest_in[1]) +
                (mat[8u + lane] * rest_in[2] + mat[12u + lane]);
        }
        memcpy(frame + 0x40u, world_rest, sizeof world_rest);

        memcpy(pos, game_guest_memory(node_ptr, sizeof pos), sizeof pos);
        memcpy(prev_disp, game_guest_memory(node_ptr + 0x10u, sizeof prev_disp), sizeof prev_disp);
        memcpy(vel, game_guest_memory(node_ptr + 0x20u, sizeof vel), sizeof vel);

        /* 0x59a13..0x59a48: old_pos[0..2] come from node_ptr; lane 3 reads the
           leftover stack dword at frame+0x5c. */
        old_pos[0] = pos[0];
        old_pos[1] = pos[1];
        old_pos[2] = pos[2];
        memcpy(&old_pos[3], frame + 0x5cu, 4u);
        memcpy(frame + 0x50u, old_pos, 3u * sizeof(float));

        for (unsigned lane = 0u; lane < 4u; ++lane) {
            target[lane] = world_rest[lane] + prev_disp[lane];
        }
        diff[0] = old_pos[0] - target[0];
        diff[1] = old_pos[1] - target[1];
        diff[2] = old_pos[2] - target[2];

        vstep[0] = vel[0] + (diff[0] * spring);
        vstep[1] = vel[1] + (spring * diff[1]);
        vstep[2] = vel[2] + (diff[2] * spring);

        wind_add_delayed_sample_body(wind, delay, base + 0x40u);
        delay = (delay + 3u) & 7u;

        pos[0] = pos[0] + ((wind[0] * wind_scale) + vstep[0]);
        pos[1] = pos[1] + (((wind[1] * wind_scale) + vstep[1]) - gravity);
        pos[2] = ((wind[2] * wind_scale) + vstep[2]) + pos[2];

        {
            const float to_x = world_rest[0] - pos[0];
            const float to_y = world_rest[1] - pos[1];
            const float to_z = world_rest[2] - pos[2];

            pos[0] = pos[0] + (restore * to_x);
            pos[1] = pos[1] + (restore * to_y);
            pos[2] = (to_z * restore) + pos[2];
        }

        if (radii_ptr == 0u) {
            radius = default_radius;
        } else {
            memcpy(&radius, game_guest_memory(radii_ptr, 4u), 4u);
            radii_ptr += 4u;
        }
        vec3_clamp_distance_body(pos, world_rest, radius);

        for (unsigned lane = 0u; lane < 4u; ++lane) {
            vel[lane] = pos[lane] - old_pos[lane];
        }
        vel[0] = vel[0] * damp;
        vel[1] = vel[1] * damp;
        vel[2] = vel[2] * damp;

        for (unsigned lane = 0u; lane < 4u; ++lane) {
            prev_disp[lane] = pos[lane] - world_rest[lane];
        }

        store_vec3(node_ptr, pos);
        memcpy(game_guest_memory(node_ptr + 0x10u, sizeof prev_disp), prev_disp, sizeof prev_disp);
        memcpy(game_guest_memory(node_ptr + 0x20u, sizeof vel), vel, sizeof vel);
    }

    {
        const uint16_t mesh_idx = game_guest_read_u16(cfg + 2u);
        const uint32_t mesh_obj = game_guest_read_u32(
            game_guest_read_u32(GAME_GUEST_FIGHTER_OBJECTS) + (uint32_t)mesh_idx * 4u);
        const uint32_t skin_args[2] = { ribbon, mesh_obj };
        const uint32_t constrain_args[2] = { mesh_obj, game_guest_read_u32(cfg + 0x28u) };

        if (game_guest_read_u32(cfg + 0x20u) == 0u) {
            (void)game_call_from(0x00059c6eu, base, 0x00056850u, 0u, 0u, skin_args, 2u);
        } else {
            (void)game_call_from(0x00059c75u, base, 0x00056910u, 0u, 0u, skin_args, 2u);
        }
        (void)game_call_from(0x00059c82u, base, GAME_FN_CHAIN_CONSTRAIN,
            0u, 0u, constrain_args, 2u);
    }
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x0005de00: cdecl (int32 count, uint32 *dst_ptrs, const vec3 *src).
   Copies `count` 12-byte vertices from `src` into `*dst_ptrs[i]`. */
static void morph_copy_vec3(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const int32_t count = (int32_t)game_guest_read_u32(entry_esp + 4u);
    uint32_t dst_ptrs = game_guest_read_u32(entry_esp + 8u);
    uint32_t src = game_guest_read_u32(entry_esp + 12u);

    for (int32_t i = 0; i < count; ++i, dst_ptrs += 4u, src += 12u) {
        const uint32_t dst = game_guest_read_u32(dst_ptrs);

        memcpy(game_guest_memory(dst, 12u), game_guest_memory(src, 12u), 12u);
    }
    kernel_return_caller_cleanup(src);
}

/* 0x0005df90: hand-written SSE 2-way morph blend (unsigned count, dst_ptrs,
   src0, w0, src1, w1). Preserves all GPRs (EAX..EDI, EBP). */
static void morph_blend2_vec3(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t count = game_guest_read_u32(entry_esp + 4u);
    uint32_t dst_ptrs = game_guest_read_u32(entry_esp + 8u);
    uint32_t src0 = game_guest_read_u32(entry_esp + 12u);
    uint32_t src1 = game_guest_read_u32(entry_esp + 20u);
    float w0;
    float w1;
    uint32_t rem = count;

    memcpy(&w0, game_guest_memory(entry_esp + 16u, 4u), 4u);
    memcpy(&w1, game_guest_memory(entry_esp + 24u, 4u), 4u);

    while (rem >= 4u) {
        float a[12];
        float b[12];
        float out[12];
        uint32_t dsts[4];

        memcpy(a, game_guest_memory(src0, sizeof a), sizeof a);
        memcpy(b, game_guest_memory(src1, sizeof b), sizeof b);
        memcpy(dsts, game_guest_memory(dst_ptrs, sizeof dsts), sizeof dsts);
        for (unsigned k = 0u; k < 12u; ++k) {
            out[k] = (a[k] * w0) + (b[k] * w1);
        }
        store_vec3(dsts[0], out + 0u);
        store_vec3(dsts[1], out + 3u);
        store_vec3(dsts[2], out + 6u);
        store_vec3(dsts[3], out + 9u);
        src0 += 48u;
        src1 += 48u;
        dst_ptrs += 16u;
        rem -= 4u;
    }
    while (rem > 0u) {
        float a[3];
        float b[3];
        float out[3];
        const uint32_t dst = game_guest_read_u32(dst_ptrs);

        memcpy(a, game_guest_memory(src0, sizeof a), sizeof a);
        memcpy(b, game_guest_memory(src1, sizeof b), sizeof b);
        out[0] = (a[0] * w0) + (b[0] * w1);
        out[1] = (a[1] * w0) + (b[1] * w1);
        out[2] = (a[2] * w0) + (b[2] * w1);
        store_vec3(dst, out);
        src0 += 12u;
        src1 += 12u;
        dst_ptrs += 4u;
        --rem;
    }
    /* 0x5df90 saves/restores EAX..EDI, EBP; only ESP pops the return address. */
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* 0x0005e210: cdecl 3-way morph blend (int32 count, dst_ptrs, src0, w0,
   src1, w1, src2, w2). Exact float order: (src0*w0 + src1*w1) + src2*w2. */
static void morph_blend3_vec3(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const int32_t count = (int32_t)game_guest_read_u32(entry_esp + 4u);
    uint32_t dst_ptrs = game_guest_read_u32(entry_esp + 8u);
    uint32_t src0 = game_guest_read_u32(entry_esp + 12u);
    uint32_t src1 = game_guest_read_u32(entry_esp + 20u);
    uint32_t src2 = game_guest_read_u32(entry_esp + 28u);
    float w0;
    float w1;
    float w2;

    memcpy(&w0, game_guest_memory(entry_esp + 16u, 4u), 4u);
    memcpy(&w1, game_guest_memory(entry_esp + 24u, 4u), 4u);
    memcpy(&w2, game_guest_memory(entry_esp + 32u, 4u), 4u);

    for (int32_t i = 0; i < count; ++i, dst_ptrs += 4u, src0 += 12u, src1 += 12u, src2 += 12u) {
        float a[3];
        float b[3];
        float c[3];
        float out[3];
        const uint32_t dst = game_guest_read_u32(dst_ptrs);

        memcpy(a, game_guest_memory(src0, sizeof a), sizeof a);
        memcpy(b, game_guest_memory(src1, sizeof b), sizeof b);
        memcpy(c, game_guest_memory(src2, sizeof c), sizeof c);
        out[0] = ((a[0] * w0) + (b[0] * w1)) + (c[0] * w2);
        out[1] = ((a[1] * w0) + (b[1] * w1)) + (c[1] * w2);
        out[2] = ((a[2] * w0) + (b[2] * w1)) + (c[2] * w2);
        store_vec3(dst, out);
    }
    kernel_return_caller_cleanup(src0);
}

RecompFunction recomp_fighter_mesh_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0004ba70u: return vec3_clamp_distance;
    case 0x0004fd00u: return fighter_vertex_chain_constrain;
    case 0x00050510u: return fighter_strand_skin_chain;
    case 0x000591a0u: return fighter_strand_update;
    case 0x00059970u: return fighter_cloth_ribbon_update;
    case 0x0005de00u: return morph_copy_vec3;
    case 0x0005df90u: return morph_blend2_vec3;
    case 0x0005e210u: return morph_blend3_vec3;
    case 0x0026b640u: return wind_scale_by_distance;
    case 0x0026bb80u: return wind_add_delayed_sample;
    default: return NULL;
    }
}
