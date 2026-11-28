/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_GAME_HUD_TEXT_H
#define DOA2U_RECOMP_GAME_HUD_TEXT_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The game's own lettering for the runner's HUD readouts.
 *
 * Sparring's info bar (sparring_hud_update, 0x291900; the bar itself is
 * 0x28e610) prints its labels and units ("Damage", "pts") through the game's
 * text engine (ui_draw_text, 0xb20b0) in the 720x480 pretransformed 2D layer:
 * the system font (charset 0, style 0), scale 0.9, lavender (0xffd3c8ff),
 * layer 3. Its numbers go through the game's score digits (0xbb370), white
 * and wider spaced. This module draws both the same way, so a readout cannot
 * be told from the bar's. The game's blue (0xff0071fd), red (0xfffd0000),
 * green (0xff2ec36f) and yellow (0xffffff22) are the Sparring menu's player
 * colours (sparring_menu_draw_rows, 0x28fc50).
 *
 * Positions are 640x480 overlay pixels; the engine's own space is 720x480,
 * so x is scaled by 9/8 and the screen anchors use the game's 720-wide frame.
 * The presenter keeps that 16:9 layer and centers it on 21:9 and 32:9 screens
 * exactly as it does the game's HUD, so these lines follow the HUD in every
 * layout.
 *
 * Nothing is drawn here that the game does not already draw: no backing
 * rectangle, no host glyph rendering, no decoded font texture. The text is
 * queued into the game's 2D list (the same list combo_hud fills) and the
 * game's own flush draws it, so Direct3D 11 and SDL_GPU (Vulkan, Direct3D 12,
 * Metal) all get it through one path. Call it from a scene's 2D draw pass
 * (for a fight, where combo_hud's popups draw; for a menu, where the page's
 * text draws), before the list is flushed. A run writes only 2D draw
 * state, the 2D queue and its own guest buffers, never fight state, and keeps
 * no host state, so a rewind needs nothing from it. */

enum {
    RECOMP_HUD_TEXT_ARGB_LABEL = 0xffd3c8ffu,    /* Sparring's info-bar labels */
    RECOMP_HUD_TEXT_ARGB_VALUE = 0xccffffffu,    /* the same bar's values */
    RECOMP_HUD_TEXT_ARGB_POSITIVE = 0xff0071fdu, /* the Sparring menu's blue */
    RECOMP_HUD_TEXT_ARGB_NEGATIVE = 0xfffd0000u, /* the Sparring menu's red */
    RECOMP_HUD_TEXT_ARGB_CAUTION = 0xff2ec36fu,  /* its green */
    RECOMP_HUD_TEXT_ARGB_NOTE = 0xffffff22u,     /* its yellow */
    RECOMP_HUD_TEXT_LAYER = 3,                   /* Sparring's info-bar text */
    RECOMP_HUD_TEXT_CHARS = 96,                  /* one drawn line, NUL included */
};

/* Colour per run: label and value are the info bar's own; positive and
   negative are the game's blue and red. */
typedef enum RecompHudTextTone {
    RECOMP_HUD_TEXT_LABEL = 0,
    RECOMP_HUD_TEXT_VALUE = 1,
    RECOMP_HUD_TEXT_POSITIVE = 2,
    RECOMP_HUD_TEXT_NEGATIVE = 3,
} RecompHudTextTone;

/* Where x and y sit relative to the run, as the engine's alignment byte. */
typedef enum RecompHudTextAlign {
    RECOMP_HUD_TEXT_LEFT = 0,
    RECOMP_HUD_TEXT_CENTRE = 1,
    RECOMP_HUD_TEXT_RIGHT = 2,
} RecompHudTextAlign;

/* The game's screen anchors (ui_apply_screen_anchor, 0xabcb0): x and y stay
   from the top-left corner for LEFT and TOP, grow from the frame's centre for
   CENTRE and MIDDLE, and are the distance from the right or bottom edge,
   growing inward, for RIGHT and BOTTOM. A run with any other anchor than
   LEFT and TOP is drawn in the lettering, as the score digits have none. */
typedef enum RecompHudTextAnchorX {
    RECOMP_HUD_TEXT_ANCHOR_LEFT = 0,
    RECOMP_HUD_TEXT_ANCHOR_CENTRE = 1,
    RECOMP_HUD_TEXT_ANCHOR_RIGHT = 2,
} RecompHudTextAnchorX;

typedef enum RecompHudTextAnchorY {
    RECOMP_HUD_TEXT_ANCHOR_TOP = 0,
    RECOMP_HUD_TEXT_ANCHOR_MIDDLE = 1,
    RECOMP_HUD_TEXT_ANCHOR_BOTTOM = 2,
} RecompHudTextAnchorY;

typedef struct RecompHudTextStyle {
    uint32_t label, value, positive, negative; /* ARGB; 0 keeps the game's colour */
    float scale;        /* 0 keeps recomp_hud_text_scale (Sparring's 0.9); 0.2 to 4 */
    uint8_t layer;      /* 0..9; 0 keeps RECOMP_HUD_TEXT_LAYER */
    uint8_t align;      /* RecompHudTextAlign: x is the run's left, centre or right edge */
    uint8_t valign;     /* RecompHudTextAlign: y is the run's top, middle or bottom */
    uint8_t anchor_x;   /* RecompHudTextAnchorX */
    uint8_t anchor_y;   /* RecompHudTextAnchorY */
    bool numerals;      /* a plain VALUE run of digits and + - % . / ' " draws in the game's
                           white score digits, as the info bar's numbers do; false keeps the lettering */
} RecompHudTextStyle;

/* 1.0 = the engine's own size; Sparring's info bar uses 0.9. */
extern const float recomp_hud_text_scale;

/* The HUD info-bar look: lavender labels, white values, the game's blue and
   red accents, 0.9 scale, layer 3, left/top at the given position. */
void recomp_hud_text_style(RecompHudTextStyle *style);

/* True once the game's font metrics are loaded. Draws report false and
   measurement returns -1 until then; a scene only calls this during its own
   2D pass, when its text is loaded. */
bool recomp_hud_text_ready(void);

/* Width in 640x480 pixels of the run recomp_hud_text_draw would draw for the
   same tone and style (NULL: the defaults); -1 when the font is not loaded.
   Lettering is measured by the game's own ui_text_measure_width (0xaef60),
   score digits by their advances. */
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style);

/* One line's height in 640x480 pixels at scale; -1 when the font is not
   loaded. Read from the game's font metrics the engine uses for vertical
   alignment and newlines. */
int recomp_hud_text_height(float scale);

/* Claims the runner asset area's buffers and reads
   RECOMP_GAME_HUD_TEXT_DEMO. Call after recomp_runner_assets_reset. */
void recomp_game_hud_text_install(void);

/* Draws one run at a 640x480 position with the tone's colour. Returns false
   for empty text, a style the engine cannot draw, or before the font loads. */
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone,
    const RecompHudTextStyle *style);

/* Draws a label at x, left-aligned, and a value ending at x + width,
   right-aligned, on the same baseline row: the info bar's own layout. */
bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width,
    RecompHudTextTone tone, const RecompHudTextStyle *style);

/* Guest hooks for the demo behind RECOMP_GAME_HUD_TEXT_DEMO=1: a label with a
   plus value, a minus value and two plain values in Sparring's bottom right
   corner, below its info bar's rows. =2 draws in every scene, for testing. */
RecompFunction recomp_game_hud_text_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
