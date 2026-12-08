/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_STAGE_SELECT_H
#define DOA2U_RECOMP_STAGE_SELECT_H

#include "runtime.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stage Select's row builders and lookups with Tengu's stage added (issue
   #117), or NULL for other addresses. */
RecompFunction recomp_stage_select_lookup_manual(uint32_t guest_address);
/* The row the current list gives a stage id, or 0xff when it is not listed.
   Mirrors stage_select_build_rows before it writes the rows. */
uint8_t recomp_stage_select_row_for_stage(uint8_t stage);
/* Before the grid opens on a remembered stage: a Miyama, Aerial Gardens or
   Great Opera variant is what its row shows, which stage_select_build_rows
   keeps (offline, for the alt rows). */
void recomp_stage_select_show_stage(uint8_t stage);
/* Called when Stage Select opens (0x1357a0) with the default Random row;
   returns the row to open on instead. */
typedef uint8_t (*RecompStageOpenHook)(uint8_t default_row);
void recomp_stage_select_set_open_hook(RecompStageOpenHook hook);
/* Called with the stage id a confirmed row commits (not for Random's 0xff). */
typedef void (*RecompStageConfirmHook)(uint8_t stage);
void recomp_stage_select_set_confirm_hook(RecompStageConfirmHook hook);

#ifdef __cplusplus
}
#endif

#endif
