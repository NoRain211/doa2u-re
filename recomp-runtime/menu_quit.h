/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_MENU_QUIT_H
#define DOA2U_RECOMP_MENU_QUIT_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Quit Game, the main menu's last entry: its label, made from the menu's
   own lettering, and an icon in the style of the mode icons. Choosing it
   quits to the desktop at once. */

/* Call at each boot, after recomp_runner_assets_reset and before the game
   runs: takes its guest memory and draws the icon. */
/* Before install: the Jukebox's entry, before Quit Game, enters Options
   after calling request. NULL (the default) leaves it out. A Live logon or
   logoff changes it mid-run: the entry follows at the next menu build, and
   until then a NULL request leaves its confirm entering plain Options. */
void recomp_menu_quit_set_jukebox(void (*request)(void));
/* Before install: PC Settings' entry, before the Jukebox's, enters Options
   after calling request. NULL (the default) leaves it out. */
void recomp_menu_quit_set_pc_settings(void (*request)(void));
void recomp_menu_quit_install(void);
/* The shared 256-entry grey/alpha palette created by recomp_menu_quit_install. */
uint32_t recomp_menu_picture_palette(void);
/* Draws a 128x128 menu picture into a runner sprite slot in that palette. */
void recomp_menu_write_picture(unsigned slot, float squeeze, void (*draw)(float, uint8_t *, uint8_t *));
/* Slices the second word from a two-word group-7 menu label (such as TEAM BATTLE
   -> BATTLE) with the menu labels' brightness ramp and drop shadow. */
bool recomp_menu_make_second_word_label(uint32_t source_sprite, unsigned slot, const char *name);
/* Builds the BONUS category label from group-7 letter slices. */
bool recomp_menu_make_bonus_label(unsigned slot);
/* Runner-owned sub-entries (0 when disabled) and lazy label builders for
   categories that host PC Settings or the Jukebox. */
uint32_t recomp_menu_quit_pc_entry(void);
uint32_t recomp_menu_quit_jukebox_entry(void);
void recomp_menu_quit_ensure_pc_label(void);
void recomp_menu_quit_ensure_jukebox_label(void);
RecompFunction recomp_menu_quit_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
