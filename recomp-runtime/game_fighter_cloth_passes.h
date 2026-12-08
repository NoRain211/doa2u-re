/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Internal to game_fighter_cloth.c and game_fighter_cloth_passes.c: the
   0x51f20 relaxation and yaw limit passes. Every pass takes the 0x51f20
   register file and its aligned frame pointer; the yaw passes also take its
   entry ESP. See game_fighter_cloth.c. */
#ifndef GAME_FIGHTER_CLOTH_PASSES_H
#define GAME_FIGHTER_CLOTH_PASSES_H

#include "game_decomp_abi.h"

/* Defined in game_fighter_cloth_passes.c. */
void game_cloth_yaw_setup(RecompRegisters *r, uint32_t sp, uint32_t entry);
void game_cloth_relax(RecompRegisters *r, uint32_t sp);
void game_cloth_yaw_pass(RecompRegisters *r, uint32_t sp, uint32_t entry);

#endif
