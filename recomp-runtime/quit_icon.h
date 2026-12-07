/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_QUIT_ICON_H
#define DOA2U_RECOMP_QUIT_ICON_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { QUIT_ICON_SIZE = 128 };

/* Draws the main menu's Quit Game picture: grey (0-255) and alpha per pixel,
   rows top down. squeeze narrows it about its centre (0.75 for the game's
   widescreen pictures, 1 for the others). */
void recomp_quit_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for the Jukebox's picture: a record and a quaver. */
void recomp_jukebox_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for PC Settings' picture: a monitor and a gear. */
void recomp_pc_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for the Battle category's picture: crossed blades over a crest. */
void recomp_battle_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for the Extras/Bonus category's picture: film strip, gallery frame and music note. */
void recomp_extras_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for the Settings category's picture: a three-slider control panel. */
void recomp_settings_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);
/* The same for DOA ONLINE's DOA TV picture: a broadcast TV with antennas and play mark. */
void recomp_tv_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE]);

#ifdef __cplusplus
}
#endif

#endif
