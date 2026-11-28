/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FIGHT_MENU_H
#define DOA2U_RECOMP_FIGHT_MENU_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Two entries the runner adds to the fight's own pause menu, offline only:
   PHOTO MODE (free camera, frozen scene, hidden HUD) and QUICK SETTINGS (the
   PC Settings page over the paused fight). Online the game never pauses, so
   the menu keeps the game's list untouched. */

typedef struct RecompFightMenuHost {
    /* The free camera can fly this run: its hooks are installed, and the game
       is offline. False leaves PHOTO MODE out. */
    bool (*photo_available)(void);
    /* PHOTO MODE chosen: the pause menu is closing; the host takes it up. */
    void (*photo_enter)(void);
    /* QUICK SETTINGS chosen: the host opens its page. */
    void (*quick_open)(void);
    /* Called instead of the pause menu's update while the page is open. */
    void (*quick_input)(void);
    /* Called instead of the pause menu's draw while the page is open. */
    void (*quick_draw)(void);
    /* True while the page is open; its input closes it. */
    bool (*quick_active)(void);
    /* Closes it without input, when the pause menu is rebuilt or closes. */
    void (*quick_close)(void);
} RecompFightMenuHost;

/* Call at each boot, after recomp_runner_assets_reset and the host's own
   installs: takes its guest memory and its labels. */
void recomp_fight_menu_install(const RecompFightMenuHost *host);
/* Puts the pause menu back up, as leaving PHOTO MODE does. Skipped online and
   while it already asks. */
void recomp_fight_menu_reopen_pause(void);
RecompFunction recomp_fight_menu_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
