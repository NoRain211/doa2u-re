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
 * Sparring's info bar (sparring_info_bar_update, 0x28e610) prints its labels
 * and units ("Damage", "pts") through the game's text engine (ui_draw_text,
 * 0xb20b0) in the 720x480 pretransformed 2D layer: the system font (charset
 * 0, style 0), scale 0.9, lavender (0xffd3c8ff), layer 3. Its numbers go
 * through the game's score digits (0xbb370), white and wider spaced. This
 * module draws both the same way, so a readout cannot be told from the bar's.
 * The game's blue (0xff0071fd) and red (0xfffd0000) are the Sparring menu's
 * player colours (sparring_menu_draw_rows, 0x28fc50).
 *
 * Positions are 640x480 overlay pixels; the engine's own space is 720x480
 * (3:2), so x is scaled by 9/8 and the screen anchors use the game's 720-wide
 * frame. The presenter keeps that 720x480 layer inside the game's 16:9 HUD
 * frame and centres it on 21:9 and 32:9 screens exactly as it does the game's
 * HUD, so these lines follow the HUD in every layout.
 *
 * Nothing is drawn here that the game does not already draw: no backing
 * rectangle, no host glyph rendering, no decoded font texture. The text is
 * queued into the game's 2D list (the same list combo_hud fills) and the
 * game's own flush (ui_sprite_list_draw, 0xb0600) draws it, so Direct3D 11
 * and SDL_GPU (Vulkan, Direct3D 12, Metal) all get it through one path.
 *
 * Drawing happens in a draw callback (recomp_hud_text_add_draw) that the
 * module calls from its one hook on the flush, once per presented frame,
 * just before the game's flush runs. recomp_hud_text_draw and _row work only
 * there and return false anywhere else.
 *
 * What a drawn frame leaves in guest RAM. The text engine writes its working
 * variables, the 2D queue and the stack below ESP, and game code can read
 * leftover stack, so the module puts all of that back: each guest call runs
 * with the stack below ESP saved and restored, each run restores the 2D draw
 * state it resets, and after the game's flush the module puts back the
 * sprite queue, its list nodes and the text engine's variables. Guest RAM
 * outside the runner's asset area is then what it would be had nothing been
 * drawn, whatever the text was, with one exception: the first draw of a glyph
 * on a font page the scene does not otherwise bind stamps that page's texture
 * header (the XDK's SetTexture, run by the flush), which the Live fight's
 * hashes do not cover. A peer that draws a readout and one that does not (or
 * draws other text, as SyncTest's replay may) otherwise stay equal. The
 * asset area holds the module's text buffers and its frame mark (a
 * rewind restores both; the hashes ignore that area). The module keeps host
 * state in the callback list and the demo's counter, neither of which a
 * rewind restores. With no callback registered the hook calls the flush and
 * nothing else, so it is safe to leave installed during online play. */

enum {
    RECOMP_HUD_TEXT_ARGB_LABEL = 0xffd3c8ffu,    /* Sparring's info-bar labels */
    RECOMP_HUD_TEXT_ARGB_VALUE = 0xccffffffu,    /* the same bar's values */
    RECOMP_HUD_TEXT_ARGB_POSITIVE = 0xff0071fdu, /* the Sparring menu's blue */
    RECOMP_HUD_TEXT_ARGB_NEGATIVE = 0xfffd0000u, /* the Sparring menu's red */
    RECOMP_HUD_TEXT_LAYER = 3,                   /* Sparring's info-bar text */
    RECOMP_HUD_TEXT_CHARS = 96,                  /* one drawn line, NUL included */
    RECOMP_HUD_TEXT_MAX_DRAWS = 8,               /* draw callbacks at once */
};

/* Colour per run: label and value are the info bar's own; positive and
   negative are the game's blue and red. */
typedef enum RecompHudTextTone {
    RECOMP_HUD_TEXT_LABEL = 0,
    RECOMP_HUD_TEXT_VALUE = 1,
    RECOMP_HUD_TEXT_POSITIVE = 2,
    RECOMP_HUD_TEXT_NEGATIVE = 3,
} RecompHudTextTone;

/* How a run is lettered, chosen by the caller and never by its content.
   LETTERS is the text engine's lavender lettering, any printable ASCII, in the
   tone's colour. DIGITS is the game's white score digits, as the info bar's
   numbers, which draw only 0-9 + - % . / ' " and spaces (a space advances
   like a digit, so a number is right-aligned by padding it, as "%3d" does)
   and cannot be tinted: the tone is ignored, and any other character, or an
   anchor other than LEFT and TOP, makes the draw fail. */
typedef enum RecompHudTextFace {
    RECOMP_HUD_TEXT_LETTERS = 0,
    RECOMP_HUD_TEXT_DIGITS = 1,
} RecompHudTextFace;

/* Where x sits relative to the run: its left edge, centre or right edge. */
typedef enum RecompHudTextHAlign {
    RECOMP_HUD_TEXT_LEFT = 0,
    RECOMP_HUD_TEXT_CENTRE = 1,
    RECOMP_HUD_TEXT_RIGHT = 2,
} RecompHudTextHAlign;

/* Where y sits relative to the run: its top, middle or bottom edge. */
typedef enum RecompHudTextVAlign {
    RECOMP_HUD_TEXT_TOP = 0,
    RECOMP_HUD_TEXT_MIDDLE = 1,
    RECOMP_HUD_TEXT_BOTTOM = 2,
} RecompHudTextVAlign;

/* The game's screen anchors (ui_apply_screen_anchor, 0xabcb0): x and y stay
   from the top-left corner for LEFT and TOP, grow from the frame's centre for
   CENTRE and MIDDLE, and are the distance from the right or bottom edge,
   growing inward, for RIGHT and BOTTOM. */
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
    uint8_t align;      /* RecompHudTextHAlign */
    uint8_t valign;     /* RecompHudTextVAlign */
    uint8_t anchor_x;   /* RecompHudTextAnchorX */
    uint8_t anchor_y;   /* RecompHudTextAnchorY */
    uint8_t face;       /* RecompHudTextFace; a row's label is always LETTERS */
} RecompHudTextStyle;

/* 1.0 = the engine's own size; Sparring's info bar uses 0.9. */
extern const float recomp_hud_text_scale;

/* The HUD info-bar look: lavender labels, the info bar's value colour, the
   game's blue and red accents, 0.9 scale, layer 3, left/top at the given
   position, LETTERS. */
void recomp_hud_text_style(RecompHudTextStyle *style);

/* True once the game's UI has initialised (ui_system_init, 0xafa10, which
   loads the font metrics). Draws report false and measurement returns -1
   until then. */
bool recomp_hud_text_ready(void);

/* A function that draws this frame's text with recomp_hud_text_draw and
   recomp_hud_text_row. */
typedef void (*RecompHudTextDrawFn)(void);

/* Registers or removes a draw callback; at most RECOMP_HUD_TEXT_MAX_DRAWS.
   Adding a function twice keeps one. False for NULL or a full list. The list
   outlives recomp_game_hud_text_install. */
bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw);
void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw);

/* Width in 640x480 pixels of the run recomp_hud_text_draw would draw with the
   same tone and style (NULL: the defaults); -1 when the font is not loaded or
   the run cannot be drawn. LETTERS are measured by the game's own
   ui_text_measure_width (0xaef60), DIGITS by their advances.
   Usable anywhere: outside a draw callback it puts back what the engine wrote. */
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style);

/* One line's height in 640x480 pixels at scale; -1 when the font is not
   loaded. Read from the game's font metrics the engine uses for vertical
   alignment and newlines. */
int recomp_hud_text_height(float scale);

/* Claims the runner asset area's buffers, reads RECOMP_GAME_HUD_TEXT_DEMO and
   starts the hook. Call after recomp_runner_assets_reset. */
void recomp_game_hud_text_install(void);

/* Draws one run at a 640x480 position. Returns false for empty text, a run
   or style the engine cannot draw, before the font loads, or outside a draw
   callback. Non-ASCII UTF-8 sequences and control characters other than a
   newline read as a single '?'. */
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone,
    const RecompHudTextStyle *style);

/* Draws one of the game's sprites (a runner sprite included) at its natural
   size, its top-left corner at a 640x480 position, white, on the text's layer.
   Same conditions as recomp_hud_text_draw. */
bool recomp_hud_sprite_draw(uint32_t sprite_id, int x, int y);
/* Same, with explicit scale, ARGB tint and 2D layer (0 = front .. 9 = back). */
bool recomp_hud_sprite_draw_ex(uint32_t sprite_id, int x, int y,
    float scale_x, float scale_y, uint32_t argb, uint8_t layer);

/* A label and a value on one row spanning width pixels from the position the
   style gives (align says whether x is the row's left edge, centre or right
   edge; anchors work as for a run): the label at the row's left edge, the
   value ending at its right edge, as the info bar lays them out. An empty
   label or value is left out. True when every non-empty part was drawn. */
bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width,
    RecompHudTextTone tone, const RecompHudTextStyle *style);

/* The module's one guest hook, on the game's 2D list flush (0xb0600). */
RecompFunction recomp_game_hud_text_lookup_manual(uint32_t guest_address);

/* RECOMP_GAME_HUD_TEXT_DEMO=1 registers a draw callback that shows a label
   with a plus value, a minus value and two plain values in Sparring's and
   Training's bottom right corner, below the info bar's rows; =2 draws in
   every scene; =3 also draws a line whose text changes with host state that a
   rewind does not restore (for SyncTest). */

#ifdef __cplusplus
}
#endif

#endif
