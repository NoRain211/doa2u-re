/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled skeleton math: the node transform 0x636d0. It keeps the
   lifted function's guest RAM writes, register results and float rounding,
   so rollback peers and SyncTest see the same state. Its callers 0x63630 and
   0x63780 stay lifted: 0x283c60's fourth lane is leftover stack
   (docs/bring-up.md), so they only match with the original call chain. */
#include "game_decomp.h"
#include "kernel_abi.h"

#include <string.h>

enum {
    /* g_node_world_position / g_node_world_direction: the two float4 results of
       0x636d0, one 32-byte scratch block; the node list copies their xyz out. */
    GUEST_NODE_POSITION = 0x00854e30,
    GUEST_NODE_DIRECTION = 0x00854e40,
};

/* One entry of the node palette 0x63510 returns: the position the draw part
   wants at +0x00 and its direction at +0x10. The two spare dwords (+0x0c and
   +0x1c) are never read by 0x636d0. */
typedef struct NodeRecord {
    float position[3];
    float unused_position;
    float direction[3];
} NodeRecord;

/* Publishes both float4 results in the 0x854e30 scratch block. */
static void store_node_result(
    const float position[4], const float direction[4])
{
    uint8_t *store = game_guest_memory(GUEST_NODE_POSITION, 2u * sizeof(float) * 4u);

    memcpy(store, position, sizeof(float) * 4u);
    memcpy(store + sizeof(float) * 4u, direction, sizeof(float) * 4u);
}

/* 0x000636d0: transform the node record at eax by the current matrix, leaving
   the world position at 0x854e30 and the world direction at 0x854e40. */
static void node_transform_apply(void)
{
    float matrix[16];
    float position[4];
    float direction[4];
    NodeRecord node;
    unsigned lane;

    memcpy(matrix, game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof matrix),
        sizeof matrix);
    memcpy(&node, game_guest_memory(recomp_runtime.registers.eax, sizeof node),
        sizeof node);

    game_transform_point_m4(matrix, node.position, position);
    game_transform_direction_m4(matrix, node.direction, direction);
    store_node_result(position, direction);

    /* The lifted body ends with the packed intermediates still in xmm0..xmm6:
       the direction, the broadcast x, the scaled rows 1 and 2, row 3, the
       translated row 2 and the position. A later routine that shuffles one of
       them forward reads the same bits as the original this way. */
    for (lane = 0; lane < 4u; ++lane) {
        recomp_runtime.xmm[0].f[lane] = direction[lane];
        recomp_runtime.xmm[1].f[lane] = node.direction[0];
        recomp_runtime.xmm[2].f[lane] =
            matrix[4u + lane] * node.direction[1];
        recomp_runtime.xmm[3].f[lane] =
            matrix[8u + lane] * node.direction[2];
        recomp_runtime.xmm[4].f[lane] = matrix[12u + lane];
        recomp_runtime.xmm[5].f[lane] =
            matrix[8u + lane] * node.position[2] + matrix[12u + lane];
        recomp_runtime.xmm[6].f[lane] = position[lane];
    }

    /* The lifted body ends with eax holding the direction address; no caller
       reads it, but keep the register as the original left it. */
    recomp_runtime.registers.eax = GUEST_NODE_DIRECTION;
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

RecompFunction recomp_game_math_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x000636d0u: return node_transform_apply;
    default: return NULL;
    }
}
