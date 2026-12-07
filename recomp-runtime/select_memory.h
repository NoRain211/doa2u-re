/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_SELECT_MEMORY_H
#define DOA2U_RECOMP_SELECT_MEMORY_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Character Select starts each pad on that pad's last confirmed character and
   costume, and Stage Select on the last confirmed stage, when PC SETTINGS'
   Remember Picks row is on (off by default). The picks are kept in <path>
   (private/last-picks.json) and applied offline only: Live selection and
   rollback keep the game's own defaults. A remembered costume the profile has
   not earned is not preselected. */
void recomp_select_memory_install(const char *path, bool online);
/* PC SETTINGS' Remember Picks row: off by default. */
void recomp_select_memory_set_enabled(bool on);
/* DOA ONLINE's logon state: while online, remembered picks stay unapplied. */
void recomp_select_memory_set_online(bool online);
/* Stage Select opening (stage_select.c): returns the remembered stage's row
   when enabled and listed, else default_row. */
uint8_t recomp_select_memory_open_row(uint8_t default_row);
/* Stage Select confirmed a stage (stage_select.c); random (0xff) is ignored. */
void recomp_select_memory_note_stage(uint8_t stage);
RecompFunction recomp_select_memory_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
