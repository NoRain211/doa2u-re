/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_REBIND_ART_H
#define DOA2U_RECOMP_REBIND_ART_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The pieces Button Config's rebinding rows draw (button_config.c). The
   atlas pieces are drawn here in grey and alpha, so one bubble becomes F, P
   or K and one keycap any key by the tint they are drawn with. The plate
   pieces cut the game's own Free Settings plate (sprite 0x19a0006, texture
   0x19a0000), so a row can be any width. */
enum {
    REBIND_ART_BUBBLE,      /* 24x24 ball, light at the top, dark rim */
    REBIND_ART_ARROW_UP,    /* 24x24, white with a dark rim; flipped for down */
    REBIND_ART_ARROW_RIGHT, /* flipped for left */
    REBIND_ART_KEY_LEFT,    /* a light keycap in three 8x24 slices */
    REBIND_ART_KEY_MIDDLE,
    REBIND_ART_KEY_RIGHT,
    REBIND_ART_BAR_TOP,     /* a rounded 8-wide bar in three slices: 4, 16 and 4 tall */
    REBIND_ART_BAR_MIDDLE,
    REBIND_ART_BAR_BOTTOM,
    REBIND_ART_CROSS,       /* 24x24 PlayStation symbols in white, for over a dark bubble */
    REBIND_ART_CIRCLE,
    REBIND_ART_SQUARE,
    REBIND_ART_TRIANGLE,
    REBIND_ART_PLATE_CAP,   /* the plate's rounded dark end, 24x30; flipped for the right end */
    REBIND_ART_PLATE_DARK,  /* 8x30 of its dark end, stretched */
    REBIND_ART_PLATE_BAR,   /* 128x30 of its grey bar, stretched */
    REBIND_ART_PLATE_EDGE,  /* the 7x30 where the bar ends */
    REBIND_ART_COUNT
};

/* Draws the atlas into its runner sprite slot and sets every piece's cell.
   Call after recomp_runner_assets_reset, as Button Config installs. */
void recomp_rebind_art_install(void);
/* A piece's sprite id for the game's sprite draws. */
uint32_t recomp_rebind_art_sprite(unsigned art);

#ifdef __cplusplus
}
#endif

#endif
