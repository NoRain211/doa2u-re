/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_MENU_CATEGORIES_H
#define DOA2U_RECOMP_MENU_CATEGORIES_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* XMB-style categories on the main menu carousel: condenses related modes
   into a single horizontal carousel slot whose sub-modes appear vertically
   above the bar when focused (Up/Down switches sub-mode, Left/Right switches
   horizontal items, A launches the selected sub-mode). */

/* Call at each boot, after recomp_menu_quit_install (or with a 256-entry
   picture palette; 0 allocates one). Resets category state and draws icons. */
void recomp_menu_categories_install(uint32_t picture_palette);

/* Called from menu_quit.c's main-menu hooks. No-ops when not installed. */
void recomp_menu_categories_on_build(void);
uint32_t recomp_menu_categories_entry(int position);
bool recomp_menu_categories_mode(int position, uint32_t *out_mode);
bool recomp_menu_categories_help(int position, uint32_t *out_help);
bool recomp_menu_categories_owns_pc_settings(void);
bool recomp_menu_categories_owns_jukebox(void);
bool recomp_menu_categories_is_pc_selected(int position);
bool recomp_menu_categories_is_jukebox_selected(int position);
void recomp_menu_categories_on_update(uint32_t menu_context, uint8_t prev_cursor, bool confirmed);

/* Manual hook for the carousel drawer (0x0012b610 -> sub_001285F0). */
RecompFunction recomp_menu_categories_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
