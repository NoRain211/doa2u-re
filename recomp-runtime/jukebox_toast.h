/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_JUKEBOX_TOAST_H
#define DOA2U_RECOMP_JUKEBOX_TOAST_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The Jukebox's now-playing toast: "album - track" in the screen's bottom
   right corner for a few seconds after a track starts, in the game's own HUD
   lettering (game_hud_text.h) so it reads like the game's text at every
   render resolution. It changes no fight or menu state: the state here is
   host-only, and the draw runs inside the game's 2D list flush like any HUD
   text. jukebox.c shows it for its own preview starts and for an assigned
   track the game starts; PC SETTINGS' Jukebox Toast row sets it on or off.
   It sits above the free camera's hint line while one shows.

   Limit: the game's font has no characters outside printable ASCII, so a
   Japanese track name, say, shows each character as "?". Text is cut to 64
   characters and then to 360 pixels of the game's font, at a character
   boundary, ending in "...". */

/* A track start, from the game thread or the thread reading bgm.afs. */
void recomp_jukebox_toast_show(const char *album, const char *track);
/* PC SETTINGS' row: Off draws nothing and drops any toast showing. */
void recomp_jukebox_toast_set_enabled(bool on);
/* Offline the toast draws through the HUD text module; online it takes its
   callback out, so a Live fight pays nothing for it. Call after
   recomp_game_hud_text_install. */
void recomp_jukebox_toast_set_online(bool online);
/* A boot: no toast from a previous run. */
void recomp_jukebox_toast_reset(void);
/* The caption and its opacity (0-255) now; false when nothing shows. */
bool recomp_jukebox_toast_current(char *text, size_t size, unsigned *alpha);

#ifdef __cplusplus
}
#endif

#endif
