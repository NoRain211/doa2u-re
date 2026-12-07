/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TV_UI_H
#define DOA2U_RECOMP_LIVE_TV_UI_H

/* Native DOA ONLINE carousel icon ("DOA TV") and native 2D match-box browser /
   watching HUD drawn through DOA2U's own sprite & system-font queue. */
#include "runtime.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the DOA TV carousel icon/label and match-box sprites into the
   runner's asset area and registers the 2D HUD draw callback. Call once per
   boot after recomp_menu_quit_install(). */
void recomp_live_tv_ui_install(uint32_t picture_palette);

/* Manual hooks for DOA ONLINE's main menu carousel (0x128370, 0x12acc0,
   0x2ae270) and footer (0x2a7f80). Called from recomp_lookup_manual(). */
RecompFunction recomp_live_tv_ui_lookup(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
