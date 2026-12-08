/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_SPECTATOR_STAGE_H
#define DOA2U_RECOMP_SPECTATOR_STAGE_H

#include "runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Keeps an online spectator's stale fighter triggers out of the stage:
   battle_side_reset (0xc3c60) and stage 51's stream exchange (0x1d28a0). */
RecompFunction recomp_spectator_stage_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
