/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "menu_quit.h"
#include "kernel_abi.h"
#include "menu_categories.h"
#include "quit_icon.h"
#include "runner_assets.h"
#include "stop_report.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* The main menu (frontend_main_menu_update, 0x13b850) is a carousel over the
   16 entries of 0x6e20a0, 28 bytes each: mode, label sprite, picture, wide
   picture (XGetVideoFlags' widescreen). 0x134330 lists the unlocked ones'
   indices at 0xdf5d18 (16 bytes; the carousel object follows at 0xdf5d28)
   and their count at 0x6e2260. Everything else reads entries through
   0x1343a0 (entry at a position) and 0x1343d0 (the selected entry's mode),
   both clamping the position to the count. A confirm plays sound 0x24 and
   then switches on the mode; modes above 0x18 do nothing.

   Quit Game is one more position after the listed ones: the count grows by
   one, and the two readers answer for that position without touching the
   list, which may already be full. Its mode, 0x13, is one no entry uses and
   the switch ignores, so the confirm sound quits to the desktop at once.

   The Jukebox (jukebox.c), when the runner turns it on, is one more position
   before Quit Game with Options' mode (0xa): its confirm enters Options as
   that entry's does, having asked for the Jukebox's page, which Options
   (pc_settings.c) then opens alone; leaving it returns to this menu.
   PC Settings, when the runner turns it on, is one more such position before
   the Jukebox, and asks for the PC Settings page the same way. */

extern void sub_00134330(void);
extern void sub_001343A0(void);
extern void sub_001343D0(void);
extern void sub_001345C0(void);
extern void sub_0013B850(void);
extern void sub_000FED70(void);
extern void sub_00127840(void);

enum {
    MENU_BUILD = 0x00134330u,
    MENU_ENTRY = 0x001343a0u,
    MENU_MODE = 0x001343d0u,
    MENU_HELP = 0x001345c0u,
    MENU_UPDATE = 0x0013b850u,
    PLAY_SOUND = 0x000fed70u,
    CAROUSEL_LEAVE = 0x00127840u,   /* thiscall (state, frames, 0) on the carousel */
    CAROUSEL = 0x00df5d28u,
    MENU_COUNT = 0x006e2260u,       /* u8 */
    SELECTED_MODE = 0x00df57b4u,    /* the mode 0x1343d0 gave this frame */

    /* Before the switch, the confirm checks the mode's slot at 0xdf5d70
       (0x134570 fills modes 0-0x18 with 2, mode 5 by the pads connected) and
       plays the "not available" sound for anything but 2. Mode 0x13 is in
       that table, always 2, no entry's, and the switch does nothing for it. */
    QUIT_MODE = 0x13,
    VERSUS_MODE = 5,
    OPTIONS_MODE = 0x0a,
    MENU_CONTEXT = 0x00df5698u,     /* +0x120: the carousel position */
    SOUND_CONFIRM = 0x24,
    LABEL_LOG_W = 7, LABEL_LOG_H = 5, PICTURE_LOG = 7, /* 128x32 and 128x128 */
    LABEL_W = 1 << LABEL_LOG_W, LABEL_H = 1 << LABEL_LOG_H, WORD_H = 24,
};

/* The label: slices of the menu's own words (group 7, all on one texture),
   slanting 0.25 px per row, in tenths of a pixel of u = x - lean(y). Q is
   the O of ONLINE with the end of RANKING's R as its tail. */
#define LEAN 0.25f
typedef struct Piece {
    recomp_utf16 c;      /* 0 for a tail drawn on the letter before */
    uint32_t sprite;
    int16_t from, to;
    int8_t top, bottom;  /* rows; 0 and 0 for all */
    int8_t dx, extra;    /* a tail's place on its letter; extra width for the letter */
    int8_t turn;         /* nonzero: the slice turned half round, row y drawn at turn - y (the slant kept) */
} Piece;
static const Piece PIECES[] = {
    {u'Q', 0x70014, 545, 675, 0, 0, 0, 1, 0}, {0, 0x70017, 170, 230, 10, 16, 8, 0, 0},
    {u'U', 0x7000a, 85, 195, 0, 0, 0, 0, 0}, {u'I', 0x7000b, 205, 265, 0, 0, 0, 0, 0},
    {u'T', 0x7000b, 85, 205, 0, 0, 0, 0, 0}, {u' ', 0, 0, 90, 0, 0, 0, 0, 0},
    {u'G', 0x7000e, 405, 530, 0, 0, 0, 0, 0}, {u'A', 0x7000e, 530, 655, 0, 0, 0, 0, 0},
    {u'M', 0x7000b, 265, 405, 0, 0, 0, 0, 0}, {u'E', 0x7000b, 405, 515, 0, 0, 0, 0, 0},
};
/* JUKEBOX from the same words: U of USER, K of TIME ATTACK (cut clear of the
   C's foot), E B O of BOOSTER. J is the I of TIME (its thick stem and top
   serif, bottom serif cut off) standing on the foot of USER's U as its hook.
   X is the arms of STORY's Y above their joint, and the same arms turned half
   round below it: the Y's thick arm (top left) carries on to the bottom right
   and its thin arm to the bottom left, as the font's X would draw them. */
static const Piece JUKEBOX_PIECES[] = {
    {u'J', 0x7000a, 115, 165, 12, 16, 0, 4, 0}, {0, 0x7000b, 205, 265, 0, 13, 1, 0, 0},
    {u'U', 0x7000a, 85, 195, 0, 0, 0, 0, 0}, {u'K', 0x7000b, 1175, 1310, 0, 0, 0, 0, 0},
    {u'E', 0x70010, 665, 780, 0, 0, 0, 0, 0}, {u'B', 0x70010, 85, 205, 0, 0, 0, 0, 0},
    {u'O', 0x70010, 205, 325, 0, 0, 0, 0, 0},
    {u'X', 0x70008, 545, 665, 0, 9, 0, 0, 0}, {0, 0x70008, 545, 665, 0, 9, 1, 0, 17},
};

/* PC SETTINGS: P of SPARRING, C of CG GALLERY, then the whole of SETTINGS,
   the game's own label for Options. */
static const Piece PC_PIECES[] = {
    {u'P', 0x70015, 185, 285, 0, 0, 0, 0, 0}, {u'C', 0x7000e, 85, 210, 0, 0, 0, 0, 0},
    {u' ', 0, 0, 90, 0, 0, 0, 0, 0}, {u'S', 0x70009, 85, 915, 0, 0, 0, 0, 0},
};

/* BONUS: B and O of BOOSTER, N of ONLINE, U of USER, and S of STORY. */
static const Piece BONUS_PIECES[] = {
    {u'B', 0x70010, 85, 205, 0, 0, 0, 0, 0},
    {u'O', 0x70010, 205, 325, 0, 0, 0, 0, 0},
    {u'N', 0x70014, 675, 800, 0, 0, 0, 0, 0},
    {u'U', 0x7000a, 85, 195, 0, 0, 0, 0, 0},
    {u'S', 0x70008, 85, 195, 0, 0, 0, 0, 0},
};

/* The help line per game language (Japanese reads English). */
static const recomp_utf16 *const HELP[6] = {
    u"Quit the game and return to the desktop.", u"Quit the game and return to the desktop.",
    u"Quitter le jeu et revenir au bureau.", u"Das Spiel beenden und zum Desktop zur\u00fcckkehren.",
    u"Esci dal gioco e torna al desktop.", u"Salir del juego y volver al escritorio.",
};

static const recomp_utf16 *const JUKEBOX_HELP[6] = {
    u"Listen to the music of DOA2U, and of DOA3, DOA4 and DOAX from your own discs.",
    u"Listen to the music of DOA2U, and of DOA3, DOA4 and DOAX from your own discs.",
    u"\u00c9couter la musique de DOA2U, et de DOA3, DOA4 et DOAX depuis vos disques.",
    u"Die Musik von DOA2U h\u00f6ren, und die von DOA3, DOA4 und DOAX von deinen Discs.",
    u"Ascolta la musica di DOA2U, e di DOA3, DOA4 e DOAX dai tuoi dischi.",
    u"Escucha la m\u00fasica de DOA2U, y la de DOA3, DOA4 y DOAX de tus discos.",
};

static const recomp_utf16 *const PC_HELP[6] = {
    u"Graphics, audio and gameplay settings for this PC.",
    u"Graphics, audio and gameplay settings for this PC.",
    u"Voici les param\u00e8tres graphiques, audio et de jeu de ce PC.",
    u"Das sind die Grafik-, Audio- und Spieleinstellungen f\u00fcr diesen PC.",
    u"Impostazioni grafiche, audio e di gioco di questo PC.",
    u"Opciones de gr\u00e1ficos, audio y juego de este PC.",
};

/* Versus takes one controller too, against the CPU (vs_cpu.c), so its line
   replaces the game's "You need at least two controllers." */
static const recomp_utf16 *const VERSUS_HELP[6] = {
    u"Fight a friend, or the CPU with one controller.",
    u"Fight a friend, or the CPU with one controller.",
    u"Affronter un ami, ou le CPU avec une seule manette.",
    u"Gegen einen Freund k\u00e4mpfen, oder mit einem Controller gegen die CPU.",
    u"Sfida un amico, o la CPU con un solo controller.",
    u"Lucha contra un amigo, o contra la CPU con un solo mando.",
};

/* ---- State -------------------------------------------------------- */

static uint32_t entry;           /* the 28-byte menu entry, in the runner's asset area */
static uint32_t picture_palette; /* shared 256-entry grey/alpha palette for menu pictures */
static int quit_position = -1;   /* the carousel position, once listed */
static bool in_update, label_made;
static bool confirming;          /* the carousel's own confirm is under way */
static bool confirmed_this_frame;

static void (*jukebox_request)(void); /* NULL: no Jukebox entry */
static uint32_t jukebox_entry;
static int jukebox_position = -1;
static bool jukebox_label_made;

static void (*pc_request)(void); /* NULL: no PC Settings entry */
static uint32_t pc_entry;
static int pc_position = -1;
static bool pc_label_made;

/* ---- Guest helpers -------------------------------------------------- */

static uint32_t u32(uint32_t address) { return *recomp_memory_u32(address); }
static void set_u32(uint32_t address, uint32_t v) { *recomp_memory_u32(address) = v; }

/* ---- The pictures --------------------------------------------------- */

/* The pictures' palette: 0 clear; 8-63 eight alphas by eight greys for
   edges and the shadow; 64-255 opaque greys. */
static uint8_t picture_index(uint8_t grey, uint8_t alpha)
{
    if (alpha >= 250u) return (uint8_t)(64u + (grey * 191u + 127u) / 255u);
    const unsigned a = (alpha * 7u + 127u) / 255u;
    return a == 0u ? 0u : (uint8_t)(a * 8u + (grey * 7u + 127u) / 255u);
}

typedef void (*IconDraw)(float, uint8_t *, uint8_t *);

void recomp_menu_write_picture(unsigned slot, float squeeze, IconDraw draw)
{
    static uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE], alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE];
    static uint8_t pixels[QUIT_ICON_SIZE * QUIT_ICON_SIZE];
    draw(squeeze, grey, alpha);
    for (uint32_t i = 0u; i < QUIT_ICON_SIZE * QUIT_ICON_SIZE; ++i) pixels[i] = picture_index(grey[i], alpha[i]);
    recomp_runner_sprite_pixels(slot, pixels);
}

static void write_picture(unsigned slot, float squeeze, IconDraw draw)
{
    recomp_menu_write_picture(slot, squeeze, draw);
}

/* ---- The label ------------------------------------------------------ */

static float lean_u(int x, int y) { return (float)x - LEAN * (float)(WORD_H - 1 - y) + LEAN * (float)WORD_H; }

/* Where pieces overlap, letter body beats outline beats clear. */
static unsigned rank(uint32_t palette_data, uint8_t index)
{
    const uint32_t argb = u32(palette_data + 4u * index);
    const unsigned alpha = argb >> 24, red = (argb >> 16) & 0xffu;
    return alpha == 0u ? 0u : red < 110u ? alpha : 256u + red;
}

/* The words' soft shadow is one dark colour at up to half alpha. Cut with
   the letters it would end in hard edges, so the label takes the letters and
   outlines only and casts its own: its coverage 4 px down, box-blurred
   (radius 2) twice, at 0.436 alpha, fitted to the game's words. */
/* The words brighten from grey at their left end to white by x 51; a letter
   moved along keeps the brightness of its new place (measured over all 16). */
static float brightness_ramp(float x)
{
    static const float RAMP[][2] = {{0, 0.64f}, {11, 0.74f}, {23, 0.76f}, {31, 0.90f}, {39, 0.915f}, {47, 0.975f}, {51, 1.0f}};
    if (x <= RAMP[0][0]) return RAMP[0][1];
    for (unsigned i = 1u; i < sizeof RAMP / sizeof RAMP[0]; ++i)
        if (x <= RAMP[i][0])
            return RAMP[i - 1][1] + (RAMP[i][1] - RAMP[i - 1][1]) * (x - RAMP[i - 1][0]) / (RAMP[i][0] - RAMP[i - 1][0]);
    return 1.0f;
}

/* The palette entry of this alpha closest to a grey; the original if none is grey. */
static uint8_t grey_index(uint32_t palette_data, uint8_t original, unsigned grey)
{
    const uint32_t want_alpha = u32(palette_data + 4u * original) >> 24;
    unsigned best = original, best_distance = 1000u;
    for (unsigned i = 0u; i < 256u; ++i) {
        const uint32_t argb = u32(palette_data + 4u * i);
        const unsigned r = (argb >> 16) & 0xffu, g = (argb >> 8) & 0xffu, b = argb & 0xffu;
        if ((argb >> 24) != want_alpha || r != g || g != b) continue;
        const unsigned d = r > grey ? r - grey : grey - r;
        if (d < best_distance) { best_distance = d; best = i; }
    }
    return (uint8_t)best;
}

#define SHADOW_RGB 0x231f1fu
#define SHADOW_GAIN 0.436f
static bool shadow_colour(uint32_t argb)
{
    return (argb & 0xffffffu) == SHADOW_RGB && (argb >> 24) <= 200u;
}

static void cast_shadow(uint32_t palette_data, uint8_t image[32][128])
{
    enum { W = 128, H = 32, DROP = 4, R = 2 };
    static float cover[H][W], pass[H][W];
    uint8_t nearest[256];
    int best[256];
    for (unsigned a = 0u; a < 256u; ++a) { nearest[a] = 0u; best[a] = 1 << 30; }
    for (unsigned i = 0u; i < 256u; ++i) {
        const uint32_t argb = u32(palette_data + 4u * i);
        if ((argb & 0xffffffu) != SHADOW_RGB) continue;
        const int alpha = (int)(argb >> 24);
        for (int a = 0; a < 256; ++a) {
            const int d = a > alpha ? a - alpha : alpha - a;
            if (d < best[a]) { best[a] = d; nearest[a] = (uint8_t)i; }
        }
    }
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            cover[y][x] = y >= DROP ? (u32(palette_data + 4u * image[y - DROP][x]) >> 24) / 255.0f : 0.0f;
    for (int n = 0; n < 2; ++n) {
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                float sum = 0.0f;
                for (int d = -R; d <= R; ++d) if (x + d >= 0 && x + d < W) sum += cover[y][x + d];
                pass[y][x] = sum / (2 * R + 1);
            }
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                float sum = 0.0f;
                for (int d = -R; d <= R; ++d) if (y + d >= 0 && y + d < H) sum += pass[y + d][x];
                cover[y][x] = sum / (2 * R + 1);
            }
    }
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            if (image[y][x] != 0u && (u32(palette_data + 4u * image[y][x]) >> 24) != 0u) continue;
            const int alpha = (int)lrintf(255.0f * SHADOW_GAIN * cover[y][x]);
            if (alpha > 0 && best[alpha > 255 ? 255 : alpha] < 1 << 30) image[y][x] = nearest[alpha > 255 ? 255 : alpha];
        }
}

/* Makes a label from pieces once the menu's art is loaded; false until then. */
static bool make_label_from(const Piece *pieces, size_t count, unsigned slot, const char *name)
{
    RecompGameSprite first;
    if (!recomp_game_sprite(pieces[0].sprite, WORD_H, &first)) return false;
    const uint32_t palette_data = first.colours;
    static uint8_t image[LABEL_H][LABEL_W];
    memset(image, 0, sizeof image);
    float pen = LEAN * (float)WORD_H, letter_pen = pen;
    for (size_t p = 0u; p < count; ++p) {
        const Piece *piece = &pieces[p];
        if (piece->c == u' ') {
            pen += piece->to / 10.0f;
            continue;
        }
        RecompGameSprite word;
        if (!recomp_game_sprite(piece->sprite, WORD_H, &word) || word.palette != first.palette) return false;
        const float u0 = piece->from / 10.0f, u1 = piece->to / 10.0f;
        const float at = piece->c == 0 ? letter_pen + piece->dx : pen;
        const int shift = (int)lrintf(at - u0);
        for (int y = 0; y < WORD_H; ++y) {
            if (piece->bottom != 0 && (y < piece->top || y >= piece->bottom)) continue;
            for (int x = 0; x < word.right - word.left; ++x) {
                const float u = lean_u(x, y);
                if (u < u0 || u >= u1) continue;
                /* Turned: the row moves to turn - y and u to at + (u1 - u). */
                const int ty = piece->turn != 0 ? piece->turn - y : y;
                if (ty < 0 || ty >= WORD_H) continue;
                const int dx = piece->turn != 0
                    ? (int)lrintf(at + u1 - u + LEAN * (float)(WORD_H - 1 - ty) - LEAN * (float)WORD_H)
                    : x + shift;
                if (dx < 0 || dx >= LABEL_W) continue;
                uint8_t index = recomp_game_sprite_index(&word, x, y);
                const uint32_t argb = u32(palette_data + 4u * index);
                if (shadow_colour(argb)) continue;
                if (rank(palette_data, index) <= rank(palette_data, image[ty][dx])) continue;
                const unsigned red = (argb >> 16) & 0xffu;
                if (red > 110u && dx != x) {
                    const float grey = red * brightness_ramp((float)dx) / brightness_ramp((float)x);
                    index = grey_index(palette_data, index, grey > 255.0f ? 255u : (unsigned)lrintf(grey));
                }
                image[ty][dx] = index;
            }
        }
        if (piece->c != 0) {
            letter_pen = pen;
            pen += u1 - u0 + piece->extra;
        }
    }
    cast_shadow(palette_data, image);
    const int width = (int)pen + 8 < LABEL_W ? (int)pen + 8 : LABEL_W;
    recomp_runner_sprite_pixels(slot, &image[0][0]);
    recomp_runner_sprite_size(slot, width, WORD_H);
    /* The label draws in the menu labels' palette. */
    recomp_runner_sprite_palette(slot, first.palette);
    fprintf(stderr, "recomp menu %s: label made, %d pixels wide\n", name, width);
    return true;
}

static bool make_label(void)
{
    return make_label_from(PIECES, sizeof PIECES / sizeof PIECES[0], RECOMP_RUNNER_SPRITE_QUIT_LABEL, "quit");
}

static bool make_jukebox_label(void)
{
    return make_label_from(JUKEBOX_PIECES, sizeof JUKEBOX_PIECES / sizeof JUKEBOX_PIECES[0],
                           RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, "jukebox");
}

static bool make_pc_label(void)
{
    return make_label_from(PC_PIECES, sizeof PC_PIECES / sizeof PC_PIECES[0], RECOMP_RUNNER_SPRITE_PC_LABEL, "pc settings");
}

bool recomp_menu_make_second_word_label(uint32_t source_sprite, unsigned slot, const char *name)
{
    RecompGameSprite word;
    if (!recomp_game_sprite(source_sprite, WORD_H, &word)) return false;
    const int width = word.right - word.left;
    bool inked[256];
    memset(inked, 0, sizeof inked);
    /* Scan only bright letter-body pixels (red >= 110, matching rank()) so dark
       outlines and drop shadows do not bridge the word gap. */
    for (int y = 0; y < WORD_H; ++y)
        for (int x = 0; x < width; ++x) {
            const uint8_t index = recomp_game_sprite_index(&word, x, y);
            const uint32_t argb = u32(word.colours + 4u * index);
            if ((argb >> 24) == 0u || ((argb >> 16) & 0xffu) < 110u) continue;
            const int u = (int)floorf(lean_u(x, y));
            if (u >= 0 && u < (int)(sizeof inked)) inked[u] = true;
        }
    int first = -1, last = -1;
    for (int u = 0; u < (int)(sizeof inked); ++u) {
        if (!inked[u]) continue;
        if (first < 0) first = u;
        last = u;
    }
    if (first < 0) return false;
    int best_start = -1, best_len = 0, run_start = -1;
    for (int u = first; u <= last; ++u) {
        if (!inked[u]) {
            if (run_start < 0) run_start = u;
        } else if (run_start >= 0) {
            const int len = u - run_start;
            if (len > best_len) { best_len = len; best_start = run_start; }
            run_start = -1;
        }
    }
    const int slice_from = best_len >= 4 ? (best_start + best_len / 2) * 10 : (first > 2 ? (first - 2) * 10 : 0);
    const int slice_to = (last + 3) * 10;
    const Piece single = {u'W', source_sprite, (int16_t)slice_from, (int16_t)slice_to, 0, 0, 0, 0, 0};
    return make_label_from(&single, 1u, slot, name);
}

uint32_t recomp_menu_picture_palette(void)
{
    return picture_palette;
}

bool recomp_menu_make_bonus_label(unsigned slot)
{
    return make_label_from(BONUS_PIECES, sizeof BONUS_PIECES / sizeof BONUS_PIECES[0], slot, "bonus");
}

uint32_t recomp_menu_quit_pc_entry(void)
{
    return pc_request != NULL ? pc_entry : 0u;
}

uint32_t recomp_menu_quit_jukebox_entry(void)
{
    return jukebox_request != NULL ? jukebox_entry : 0u;
}

void recomp_menu_quit_ensure_pc_label(void)
{
    RecompGameSprite word;
    if (!pc_label_made) pc_label_made = make_pc_label();
    else if (recomp_game_sprite(PC_PIECES[0].sprite, WORD_H, &word))
        recomp_runner_sprite_palette(RECOMP_RUNNER_SPRITE_PC_LABEL, word.palette);
}

void recomp_menu_quit_ensure_jukebox_label(void)
{
    RecompGameSprite word;
    if (!jukebox_label_made) jukebox_label_made = make_jukebox_label();
    else if (recomp_game_sprite(JUKEBOX_PIECES[0].sprite, WORD_H, &word))
        recomp_runner_sprite_palette(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, word.palette);
}

/* ---- Install -------------------------------------------------------- */

void recomp_menu_quit_install(void)
{
    quit_position = -1;
    in_update = label_made = false;
    entry = recomp_runner_alloc(28u, 4u);
    const uint32_t ids[4] = {QUIT_MODE, recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_QUIT_LABEL),
        recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_QUIT_PICTURE),
        recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_QUIT_WIDE)};
    for (unsigned i = 0u; i < 4u; ++i) set_u32(entry + 4u * i, ids[i]);

    /* The pictures' palette: 0 clear; 8-63 eight alphas by eight greys;
       64-255 opaque greys. The label's becomes the menu's at make_label. */
    uint32_t colours;
    const uint32_t palette = recomp_runner_palette(&colours);
    picture_palette = palette;
    for (unsigned i = 0u; i < 256u; ++i) {
        uint32_t a, g;
        if (i >= 64u) { a = 255u; g = (i - 64u) * 255u / 191u; }
        else { a = (i / 8u) * 255u / 7u; g = (i % 8u) * 255u / 7u; }
        set_u32(colours + 4u * i, a << 24 | g << 16 | g << 8 | g);
    }
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_QUIT_LABEL, LABEL_LOG_W, LABEL_LOG_H, palette);
    recomp_runner_sprite_size(RECOMP_RUNNER_SPRITE_QUIT_LABEL, 1, WORD_H);
    const unsigned pictures[2] = {RECOMP_RUNNER_SPRITE_QUIT_PICTURE, RECOMP_RUNNER_SPRITE_QUIT_WIDE};
    for (unsigned i = 0u; i < 2u; ++i) {
        recomp_runner_sprite(pictures[i], PICTURE_LOG, PICTURE_LOG, palette);
        recomp_runner_sprite_size(pictures[i], QUIT_ICON_SIZE, QUIT_ICON_SIZE);
        write_picture(pictures[i], i == 0u ? 1.0f : 0.75f, recomp_quit_icon_draw);
    }
    recomp_runner_text_set(RECOMP_RUNNER_TEXT_QUIT, HELP);
    recomp_runner_text_set(RECOMP_RUNNER_TEXT_VERSUS, VERSUS_HELP);

    pc_entry = 0u;
    pc_position = -1;
    pc_label_made = false;
    if (pc_request != NULL) {
        pc_entry = recomp_runner_alloc(28u, 4u);
        const uint32_t pc_ids[4] = {OPTIONS_MODE, recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_PC_LABEL),
            recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_PC_PICTURE), recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_PC_WIDE)};
        for (unsigned i = 0u; i < 4u; ++i) set_u32(pc_entry + 4u * i, pc_ids[i]);
        /* As the Jukebox's: Quit Game's palette for the pictures, the menu's for the label. */
        recomp_runner_sprite(RECOMP_RUNNER_SPRITE_PC_LABEL, LABEL_LOG_W, LABEL_LOG_H, palette);
        recomp_runner_sprite_size(RECOMP_RUNNER_SPRITE_PC_LABEL, 1, WORD_H);
        const unsigned pc_pictures[2] = {RECOMP_RUNNER_SPRITE_PC_PICTURE, RECOMP_RUNNER_SPRITE_PC_WIDE};
        for (unsigned i = 0u; i < 2u; ++i) {
            recomp_runner_sprite(pc_pictures[i], PICTURE_LOG, PICTURE_LOG, palette);
            recomp_runner_sprite_size(pc_pictures[i], QUIT_ICON_SIZE, QUIT_ICON_SIZE);
            write_picture(pc_pictures[i], i == 0u ? 1.0f : 0.75f, recomp_pc_icon_draw);
        }
        recomp_runner_text_set(RECOMP_RUNNER_TEXT_PC_MENU, PC_HELP);
    }

    jukebox_entry = 0u;
    jukebox_position = -1;
    jukebox_label_made = false;
    if (jukebox_request == NULL) return;
    jukebox_entry = recomp_runner_alloc(28u, 4u);
    const uint32_t jukebox_ids[4] = {OPTIONS_MODE, recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL),
        recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_JUKEBOX_PICTURE),
        recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_JUKEBOX_WIDE)};
    for (unsigned i = 0u; i < 4u; ++i) set_u32(jukebox_entry + 4u * i, jukebox_ids[i]);
    /* Its pictures share Quit Game's palette; its label takes the menu's. */
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, LABEL_LOG_W, LABEL_LOG_H, palette);
    recomp_runner_sprite_size(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, 1, WORD_H);
    const unsigned jukebox_pictures[2] = {RECOMP_RUNNER_SPRITE_JUKEBOX_PICTURE, RECOMP_RUNNER_SPRITE_JUKEBOX_WIDE};
    for (unsigned i = 0u; i < 2u; ++i) {
        recomp_runner_sprite(jukebox_pictures[i], PICTURE_LOG, PICTURE_LOG, palette);
        recomp_runner_sprite_size(jukebox_pictures[i], QUIT_ICON_SIZE, QUIT_ICON_SIZE);
        write_picture(jukebox_pictures[i], i == 0u ? 1.0f : 0.75f, recomp_jukebox_icon_draw);
    }
    recomp_runner_text_set(RECOMP_RUNNER_TEXT_JUKEBOX, JUKEBOX_HELP);
}

void recomp_menu_quit_set_jukebox(void (*request)(void))
{
    jukebox_request = request;
}

void recomp_menu_quit_set_pc_settings(void (*request)(void))
{
    pc_request = request;
}

/* ---- The carousel --------------------------------------------------- */

static void menu_build(void)
{
    sub_00134330();
    recomp_menu_categories_on_build();
    quit_position = jukebox_position = pc_position = -1;
    uint8_t count = *recomp_memory(MENU_COUNT, 1u);
    if (pc_entry != 0u && !recomp_menu_categories_owns_pc_settings() && count < 0xfeu) pc_position = count++;
    if (jukebox_request != NULL && !recomp_menu_categories_owns_jukebox() && count < 0xfeu) jukebox_position = count++;
    if (count >= 0xffu) return;
    quit_position = count;
    const uint8_t final_count = (uint8_t)(count + 1u);
    *recomp_memory(MENU_COUNT, 1u) = final_count;
    uint8_t *cursor = recomp_memory(MENU_CONTEXT + 0x120u, 1u);
    if (*cursor >= final_count) *cursor = 0u;
}

/* Both readers clamp the position to the count, as the game's do. */
static int clamped(uint32_t position)
{
    const uint8_t count = *recomp_memory(MENU_COUNT, 1u), p = (uint8_t)position;
    return p > count ? count : p;
}

static void menu_entry(void)
{
    if (pc_position >= 0 && clamped(kernel_arg(1u)) == pc_position) {
        RecompGameSprite word;
        if (!pc_label_made) pc_label_made = make_pc_label();
        else if (recomp_game_sprite(PC_PIECES[0].sprite, WORD_H, &word)) /* reloaded art */
            recomp_runner_sprite_palette(RECOMP_RUNNER_SPRITE_PC_LABEL, word.palette);
        kernel_return_caller_cleanup(pc_entry);
        return;
    }
    if (jukebox_position >= 0 && clamped(kernel_arg(1u)) == jukebox_position) {
        RecompGameSprite word;
        if (!jukebox_label_made) jukebox_label_made = make_jukebox_label();
        /* Reloaded art: the same piece the label's palette was taken from. */
        else if (recomp_game_sprite(JUKEBOX_PIECES[0].sprite, WORD_H, &word))
            recomp_runner_sprite_palette(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, word.palette);
        kernel_return_caller_cleanup(jukebox_entry);
        return;
    }
    if (quit_position >= 0 && clamped(kernel_arg(1u)) == quit_position) {
        RecompGameSprite word;
        if (!label_made) label_made = make_label();
        else if (recomp_game_sprite(PIECES[0].sprite, WORD_H, &word)) /* reloaded art */
            recomp_runner_sprite_palette(RECOMP_RUNNER_SPRITE_QUIT_LABEL, word.palette);
        kernel_return_caller_cleanup(entry);
        return;
    }
    const uint32_t category_entry = recomp_menu_categories_entry(clamped(kernel_arg(1u)));
    if (category_entry != 0u) {
        kernel_return_caller_cleanup(category_entry);
        return;
    }
    sub_001343A0();
}

static void menu_mode(void)
{
    const int position = clamped(*recomp_memory(kernel_arg(1u) + 0x120u, 1u));
    if (pc_position >= 0 && position == pc_position) {
        kernel_return_caller_cleanup(OPTIONS_MODE);
        return;
    }
    if (jukebox_position >= 0 && position == jukebox_position) {
        kernel_return_caller_cleanup(OPTIONS_MODE);
        return;
    }
    if (quit_position >= 0 && position == quit_position) {
        kernel_return_caller_cleanup(QUIT_MODE);
        return;
    }
    uint32_t category_mode = 0u;
    if (recomp_menu_categories_mode(position, &category_mode)) {
        kernel_return_caller_cleanup(category_mode);
        return;
    }
    sub_001343D0();
}

static void menu_help(void)
{
    const int position = clamped(*recomp_memory(MENU_CONTEXT + 0x120u, 1u));
    uint32_t category_help = 0u;
    if (kernel_arg(1u) == QUIT_MODE) kernel_return_caller_cleanup(RECOMP_RUNNER_TEXT_QUIT);
    else if (kernel_arg(1u) == VERSUS_MODE) kernel_return_caller_cleanup(RECOMP_RUNNER_TEXT_VERSUS);
    else if (pc_position >= 0 && position == pc_position) kernel_return_caller_cleanup(RECOMP_RUNNER_TEXT_PC_MENU);
    else if (jukebox_position >= 0 && position == jukebox_position)
        kernel_return_caller_cleanup(RECOMP_RUNNER_TEXT_JUKEBOX);
    else if (recomp_menu_categories_help(position, &category_help)) kernel_return_caller_cleanup(category_help);
    else sub_001345C0();
}

/* The carousel's confirm starts its leave (0x127840 with 2) just before
   its confirm sound. Other confirms in the menu's update, such as the first
   boot's region and profile screens', play the same sound, so only one
   after this leave counts as choosing an entry. */
static void carousel_leave(void)
{
    if (in_update && kernel_arg(1u) == 2u && recomp_runtime.registers.ecx == CAROUSEL) {
        confirming = true;
        confirmed_this_frame = true;
    }
    sub_00127840();
}

/* The confirm on Quit Game quits to the desktop. */
static void play_sound(void)
{
    const bool chosen = confirming && kernel_arg(1u) == SOUND_CONFIRM;
    if (chosen) confirming = false;
    const int position = clamped(*recomp_memory(MENU_CONTEXT + 0x120u, 1u));
    if (chosen && quit_position >= 0 && u32(SELECTED_MODE) == QUIT_MODE && position == quit_position) {
        fprintf(stderr, "recomp menu quit: quitting\n");
        recomp_stop(0, "player-quit");
    }
    if (chosen && jukebox_request != NULL &&
        ((jukebox_position >= 0 && position == jukebox_position) ||
         recomp_menu_categories_is_jukebox_selected(position))) {
        jukebox_request();
        fprintf(stderr, "recomp menu jukebox: entering Options for the Jukebox\n");
    }
    if (chosen && pc_request != NULL &&
        ((pc_position >= 0 && position == pc_position) ||
         recomp_menu_categories_is_pc_selected(position))) {
        pc_request();
        fprintf(stderr, "recomp menu pc settings: entering Options for PC Settings\n");
    }
    sub_000FED70();
}

static void menu_update(void)
{
    const uint32_t scene_context = kernel_arg(1u);
    const uint8_t prev_cursor = *recomp_memory(MENU_CONTEXT + 0x120u, 1u);
    in_update = true;
    confirming = false;
    confirmed_this_frame = false;
    sub_0013B850();
    const uint32_t saved_eax = recomp_runtime.registers.eax;
    recomp_menu_categories_on_update(scene_context, prev_cursor, confirmed_this_frame);
    recomp_runtime.registers.eax = saved_eax;
    in_update = confirming = confirmed_this_frame = false;
}

RecompFunction recomp_menu_quit_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case MENU_BUILD: return menu_build;
    case MENU_ENTRY: return menu_entry;
    case MENU_MODE: return menu_mode;
    case MENU_HELP: return menu_help;
    case MENU_UPDATE: return menu_update;
    case PLAY_SOUND: return play_sound;
    case CAROUSEL_LEAVE: return carousel_leave;
    default: return NULL;
    }
}
