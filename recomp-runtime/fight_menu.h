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
   PC Settings page over the paused fight). Sparring's own menu gets the same
   two, below its QUIT. Online the game never pauses, so the menu keeps the
   game's list untouched. */

typedef struct RecompFightMenuHost {
    /* The free camera can fly this run: its hooks are installed, and the game
       is offline. False leaves PHOTO MODE out. */
    bool (*photo_available)(void);
    /* PHOTO MODE chosen: the pause menu is closing; the host takes it up,
       driven by port, the pad of whoever paused. */
    void (*photo_enter)(uint32_t port);
    /* QUICK SETTINGS chosen: the host opens its page. False (no page to open)
       leaves the menu as it is, without the confirm sound. NULL leaves QUICK
       SETTINGS out; the other members may be NULL unless marked required. */
    bool (*quick_open)(void);
    /* Required with quick_open. While the page is open: its input, with the
       pause menu's own update still run behind it on cleared presses. */
    void (*quick_input)(void);
    /* Required with quick_open. Drawn in place of the pause menu while the
       page is open. */
    void (*quick_draw)(void);
    /* True while the page is open; its input closes it. */
    bool (*quick_active)(void);
    /* Closes it without input, when the pause menu is rebuilt or closes. */
    void (*quick_close)(void);
    /* QUICK SETTINGS may be listed: false in a synctest or rollback run, whose
       replays rewind the guest but not the page. NULL means always. */
    bool (*quick_available)(void);
} RecompFightMenuHost;

/* Call at each boot, after recomp_runner_assets_reset and the host's own
   installs: takes its guest memory and its labels. */
void recomp_fight_menu_install(const RecompFightMenuHost *host);
/* Puts the pause menu back up, as leaving PHOTO MODE does. Skipped online and
   while it already asks. */
void recomp_fight_menu_reopen_pause(void);

/* The pause menu's input and sound, for pages drawn over it. The buttons are
   those pressed this frame on the pad of the player who paused (the other
   pads do nothing, as in the game's menu; in Sparring, its menu's pad), plus the game's own repeat of a
   held direction; the sound is the game's, by id. */
uint32_t recomp_fight_menu_buttons(void);
void recomp_fight_menu_sound(unsigned id);

/* The pause menu's own drawing, so other runner pages look like the game's.
   Coordinates are its 1/16 pixels (26 px rows). recomp_fight_menu_plate draws
   a row's plate, in the player's colours when selected; title draws the
   PAUSED-style plate and header; text draws a row's label in its font and
   colour, aligned to x as the game's text flags' bits 0-1 align it
   (RECOMP_FIGHT_TEXT_*); description draws the bottom line. */
enum { RECOMP_FIGHT_TEXT_LEFT = 0u, RECOMP_FIGHT_TEXT_CENTRE = 1u, RECOMP_FIGHT_TEXT_RIGHT = 2u };
void recomp_fight_menu_plate(int x, int y, int width, bool selected);
void recomp_fight_menu_title(int x, int y, int width, uint32_t text);
void recomp_fight_menu_text(uint32_t text, int x, int y, bool bright, unsigned align);
void recomp_fight_menu_description(uint32_t text);
RecompFunction recomp_fight_menu_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
