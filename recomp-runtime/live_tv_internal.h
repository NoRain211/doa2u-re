/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TV_INTERNAL_H
#define DOA2U_RECOMP_LIVE_TV_INTERNAL_H

/* Narrow internal seam between live_tv.c (state machine, shadow host,
   publisher) and live_tv_input.c (host pad filter, native menu cursor hooks,
   fallback text overlay). */
#include "live_tv.h"

#include <stdbool.h>
#include <stdint.h>

enum {
    TV_SFX_MOVE = 0x23u,
    TV_SFX_CONFIRM = 0x24u,
    TV_SFX_CANCEL = 0x29u,
};

/* Core actions invoked by live_tv_input.c. */
void recomp_live_tv_sync_backend(void);
bool recomp_live_tv_has_backend(void);
void recomp_live_tv_set_now_ms(uint64_t now_ms);
bool recomp_live_tv_native_ui_enabled(void);
bool recomp_live_tv_real_kid_active(void);
bool recomp_live_tv_step_back_queued(void);
bool recomp_live_tv_enforce_fighter_isolation(void);
bool recomp_live_tv_menu_shortcuts_allowed(void);
bool recomp_live_tv_can_step_back_now(void);
void recomp_live_tv_play_ui_sfx(uint32_t sfx_id);
void recomp_live_tv_set_selected_row(int row);
void recomp_live_tv_refresh_list(void);
void recomp_live_tv_decline_offer(void);
void recomp_live_tv_leave_from_pad(void);
bool recomp_live_tv_highlighted_friend(int cursor, RecompLiveFriend *out);

/* Input state hooks invoked by live_tv.c. */
void recomp_live_tv_input_reset(void);
void recomp_live_tv_input_swallow_held(void);

#endif
