/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FRAME_DATA_INTERNAL_H
#define DOA2U_RECOMP_FRAME_DATA_INTERNAL_H

#include "frame_data.h"

#include <stdbool.h>
#include <stdint.h>

/* Internal boundary between rollback-tracked simulation state (frame_data.c)
   and host-only HUD presentation / hotkey state (frame_data_view.c). */
typedef struct RecompFrameLiveSide {
    uint8_t status;
    uint8_t facing;
    uint16_t combo_damage;
    uint16_t max_combo;
    uint16_t crit_damage;
    uint16_t crit_limit;
} RecompFrameLiveSide;

typedef enum RecompFramePresentStatus {
    RECOMP_FRAME_PRESENT_RESET, /* off or left tracked match: clear view and lock */
    RECOMP_FRAME_PRESENT_HIDE,  /* in match, temporarily paused/hidden: hide only */
    RECOMP_FRAME_PRESENT_SHOW,  /* active fight: poll keys and publish snapshot */
} RecompFramePresentStatus;

/* Simulation queries exposed to frame_data_view.c. */
const RecompFrameLiveSide *recomp_frame_data_live_side(unsigned side);
uint32_t recomp_frame_data_clock(void);
bool recomp_frame_data_is_online(void);
bool recomp_frame_data_panel_visible(void);

/* Present-hook poll, not a pure query: may reset simulation-tracked state.
   Call only from the per-frame draw hook (frame_data_draw). */
RecompFramePresentStatus recomp_frame_data_present_poll(void);

/* Host-view lifecycle called from frame_data.c (never during rollback resim). */
void recomp_frame_data_view_install(bool on);
void recomp_frame_data_view_reset(void);
void recomp_frame_data_view_sync(bool on);

#endif
