/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_JUKEBOX_TOAST_H
#define DOA2U_RECOMP_JUKEBOX_TOAST_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The Jukebox's now-playing toast: "album - track" in the screen's corner for
   a few seconds after a track starts, drawn by the presenters' host overlay
   (recomp_overlay_toast_hook, overlay_text.h) so it reads at every render
   resolution. It is pure host state: it reads no guest memory and changes no
   fight or menu state. jukebox.c shows it for its own preview starts and for
   an assigned track the game starts; PC SETTINGS' Jukebox Toast row sets it
   on or off.

   Limit: the overlay's font is ImGui's built-in Latin one, so characters
   outside it (a Japanese track name, say) show as "?". Text is cut to 64
   characters at a character boundary, ending in "...". */

/* A track start, from the game thread or the thread reading bgm.afs. */
void recomp_jukebox_toast_show(const char *album, const char *track);
/* PC SETTINGS' row: Off draws nothing and drops any toast showing. */
void recomp_jukebox_toast_set_enabled(bool on);
/* A boot: no toast from a previous run. */
void recomp_jukebox_toast_reset(void);
/* The caption and its opacity (0-255) now; false when nothing shows. */
bool recomp_jukebox_toast_current(char *text, size_t size, unsigned *alpha);

#ifdef __cplusplus
}
#endif

#endif
