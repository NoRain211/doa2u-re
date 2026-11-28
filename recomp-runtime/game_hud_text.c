/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_hud_text.h"
#include "d3d8_adapter.h"
#include "kernel_abi.h"
#include "runner_assets.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The game's own HUD lettering, drawn by the game.
 *
 * Sparring's info bar (0x28e610) has two ways to print. Its labels and units
 * ("Damage", "pts") go through the text engine: ui_draw_text (0xb20b0) takes a
 * 0x20-byte descriptor {0x20, 0x108, text, x, y, colour, flags, max width,
 * 0x40, 0x30, scale x, scale y}, coordinates in 1/16 px of the 720x480
 * pretransformed 2D layer. Flags byte 0 is the alignment/anchor byte, bit 12
 * kerning, bit 15 uniform scale, bits 16-23 the 2D layer, bits 24-27 the font
 * style and bit 28 must be set or nothing is drawn. The glyphs come from the
 * system font and are queued by ui_draw_sprite (0xb1060) into the game's 2D
 * list, which ui_sprite_list_draw (0xb0600) flushes. Its numbers ("40", "100",
 * "%") go through the score-digit routine (0xbb370, 0xbaf70): one sprite per
 * character (digits, + - % . / ' "), each advancing int(width x scale) px
 * (14 for digits, % + -; 12 for /; 10 for . and "; 8 for '), left to right
 * from the origin (0x8a0980) in white. A number is right-aligned by padding
 * it with spaces ("%3d", 0x442144), which advance as a digit does.
 *
 * Plain values use the score digits and everything else the lettering, so a
 * run looks as the game's own bar does. The text is queued into the same list
 * the game flushes, so Direct3D 11 and SDL_GPU all get it through one path,
 * it follows the game's HUD scaling and widescreen placement, and it writes
 * no fight state. */

enum {
    UI_TEXT_DRAW = 0x000b20b0u,     /* int ui_draw_text(desc, continuation) */
    UI_TEXT_MEASURE = 0x000aef60u,  /* float ui_text_measure_width(state, scale) */
    UI_STATE_RESET = 0x0006baa0u,   /* void ui_draw_state_reset(void) */
    UI_LIST_DRAW = 0x000b0600u,     /* void ui_sprite_list_draw(void) */
    SCORE_DIGITS = 0x000bb370u,     /* int draw_score_digits(const char *) */
    CHARSET_FONT_LINE = 0x0088eec0u, /* per-charset 12-byte metrics; first short is the line height */
    TEXT_FIT_WIDTH = 0x008a0910u,   /* float the engine keeps between text calls */
    BATTLE_MODE = 0x0087cfa0u,      /* u8: 9 and 10 are Sparring and Training */
    ORIGIN = 0x008a0980u,           /* i16 x, y: the 2D draw origin, 1/16 px */
    SPRITE_MODE = 0x008a0998u,      /* u8: the info bar sets 2 for its digits */
    DESCRIPTOR_BYTES = 0x20u,
    MEASURE_BYTES = 0x10u,
    /* The engine's pretransformed layer is 720x480; callers use 640x480. */
    X_SCALE = 18,                   /* x640 * 9/8 * 16 (1/16 px) */
    Y_SCALE = 16,
    /* The info bar's digit rows sit 5.5 px above its label rows at scale 0.9. */
    DIGIT_RISE = 88,                /* 1/16 px at scale 0.9 */
};

extern void sub_000B0600(void);

const float recomp_hud_text_scale = 0.9f;

/* Everything a run writes lives in guest memory, so a rewind (SyncTest,
   rollback) restores it with the rest of the frame: one text buffer, reused
   by every run, and the demo's frame mark. */
static uint32_t text_buffer;    /* RECOMP_HUD_TEXT_CHARS UTF-16 units */
static uint32_t descriptor;     /* the ui_draw_text descriptor */
static uint32_t measure_state;  /* ui_text_measure_width's font run */
static uint32_t demo_mark;      /* u32: the frame the demo last drew in */

static bool demo, demo_everywhere;
static unsigned demo_draws;

/* ---- Guest helpers ------------------------------------------------------ */

static uint16_t get_u16(uint32_t at) { uint16_t v; memcpy(&v, recomp_memory(at, 2u), 2u); return v; }
static void put_u16(uint32_t at, uint16_t v) { memcpy(recomp_memory(at, 2u), &v, 2u); }
static void put_u32(uint32_t at, uint32_t v) { memcpy(recomp_memory(at, 4u), &v, 4u); }
static void put_f32(uint32_t at, float v) { memcpy(recomp_memory(at, 4u), &v, 4u); }

/* The font metrics the engine reads for line height and vertical alignment:
   u16 line height at 0x88eec0 for charset 0, in pixels at scale 1. */
static int font_line_height(void) { return (int)get_u16(CHARSET_FONT_LINE); }

bool recomp_hud_text_ready(void) { return font_line_height() > 0; }

/* The 2D draw state ui_draw_state_reset (0x6baa0) and the text engine rewrite,
   kept so a run drawn in the middle of a game page leaves that page's state as
   it was. The sprite queue (tail 0x8a0754, entry count 0x8a0758) is not here:
   restoring it would rewind the queue over the runs just drawn. */
static const struct { uint32_t at, size; } STATE[] = {
    {0x0088ee90u, 8u},    /* clip */
    {0x0088eeb0u, 8u},    /* text scale */
    {0x0089c058u, 4u},
    {0x008a0910u, 4u},    /* text fit width */
    {0x008a0938u, 8u},
    {0x008a0980u, 0x22u}, /* origin, size, scale, mode, viewport */
};
enum { STATE_BYTES = 8 + 8 + 4 + 4 + 8 + 0x22 };

static uint8_t saved_state[STATE_BYTES];

static void state_save(void)
{
    size_t offset = 0u;
    for (size_t i = 0u; i < sizeof STATE / sizeof STATE[0]; ++i) {
        memcpy(saved_state + offset, recomp_memory(STATE[i].at, STATE[i].size), STATE[i].size);
        offset += STATE[i].size;
    }
}

static void state_restore(void)
{
    size_t offset = 0u;
    for (size_t i = 0u; i < sizeof STATE / sizeof STATE[0]; ++i) {
        memcpy(recomp_memory(STATE[i].at, STATE[i].size), saved_state + offset, STATE[i].size);
        offset += STATE[i].size;
    }
}

/* Printable ASCII becomes the same UTF-16 code point; a newline keeps its
   meaning and anything else reads as '?'. Text past the buffer is cut. */
static bool put_ascii(uint32_t buffer, const char *text)
{
    size_t n = 0u;
    if (text == NULL) return false;
    for (; text[n] != '\0' && n < RECOMP_HUD_TEXT_CHARS - 1u; ++n) {
        uint16_t value;
        const unsigned char c = (unsigned char)text[n];
        if (c == '\n') value = 10u;
        else if (c >= 0x20u && c <= 0x7eu) value = c;
        else value = '?';
        put_u16(buffer + 2u * (uint32_t)n, value);
    }
    put_u16(buffer + 2u * (uint32_t)n, 0u);
    return n != 0u;
}

/* ---- Style -------------------------------------------------------------- */

void recomp_hud_text_style(RecompHudTextStyle *style)
{
    if (style == NULL) return;
    *style = (RecompHudTextStyle){
        RECOMP_HUD_TEXT_ARGB_LABEL, RECOMP_HUD_TEXT_ARGB_VALUE,
        RECOMP_HUD_TEXT_ARGB_POSITIVE, RECOMP_HUD_TEXT_ARGB_NEGATIVE,
        recomp_hud_text_scale, RECOMP_HUD_TEXT_LAYER,
        RECOMP_HUD_TEXT_LEFT, RECOMP_HUD_TEXT_LEFT,
        RECOMP_HUD_TEXT_ANCHOR_LEFT, RECOMP_HUD_TEXT_ANCHOR_TOP, true};
}

static uint32_t tone_colour(const RecompHudTextStyle *style, RecompHudTextTone tone)
{
    const uint32_t fallback[4] = {RECOMP_HUD_TEXT_ARGB_LABEL, RECOMP_HUD_TEXT_ARGB_VALUE,
        RECOMP_HUD_TEXT_ARGB_POSITIVE, RECOMP_HUD_TEXT_ARGB_NEGATIVE};
    uint32_t chosen;
    switch (tone) {
    case RECOMP_HUD_TEXT_LABEL: chosen = style->label; break;
    case RECOMP_HUD_TEXT_VALUE: chosen = style->value; break;
    case RECOMP_HUD_TEXT_POSITIVE: chosen = style->positive; break;
    case RECOMP_HUD_TEXT_NEGATIVE: chosen = style->negative; break;
    default: return fallback[RECOMP_HUD_TEXT_LABEL];
    }
    return chosen != 0u ? chosen : fallback[tone];
}

static void resolved_style(const RecompHudTextStyle *in, RecompHudTextStyle *out)
{
    if (in == NULL) {
        recomp_hud_text_style(out);
        return;
    }
    *out = *in;
    if (!(out->scale > 0.0f)) out->scale = recomp_hud_text_scale;
    if (out->layer == 0u) out->layer = RECOMP_HUD_TEXT_LAYER;
    if (out->scale < 0.2f) out->scale = 0.2f;
    if (out->scale > 4.0f) out->scale = 4.0f;
}

/* The engine's alignment byte plus its fixed font state: style 0, English
   glyph variants, kerning and uniform scale as the game's own text state
   sets them (Sparring's flags 0x30031102 are layer 3 and byte 0x02 here). */
static uint32_t text_flags(const RecompHudTextStyle *style)
{
    const unsigned align = style->align < 3u ? style->align : RECOMP_HUD_TEXT_LEFT;
    const unsigned valign = style->valign < 3u ? style->valign : RECOMP_HUD_TEXT_LEFT;
    const unsigned anchor_x = style->anchor_x < 3u ? style->anchor_x : RECOMP_HUD_TEXT_ANCHOR_LEFT;
    const unsigned anchor_y = style->anchor_y < 3u ? style->anchor_y : RECOMP_HUD_TEXT_ANCHOR_TOP;
    const uint32_t byte0 = (uint32_t)(align | valign << 2 | anchor_x << 4 | anchor_y << 6);
    const uint32_t layer = (style->layer <= 9u ? style->layer : RECOMP_HUD_TEXT_LAYER) << 16;
    return 0x10000000u /* the engine draws nothing without this */ | 0x00008000u | 0x00001000u |
        0x00000100u /* English */ | layer | byte0;
}

/* ---- Score digits -------------------------------------------------------- */

/* Width in 720-layer pixels of a run of the score digits, 0 for a run that
   holds a character the routine does not draw. */
static int digit_advance(char c)
{
    if (c >= '0' && c <= '9') return 14;
    switch (c) {
    case '%': case '+': case '-': case ' ': return 14;
    case '/': return 12;
    case '.': case '"': return 10;
    case '\'': return 8;
    default: return 0;
    }
}

static bool is_number(const char *text)
{
    if (text == NULL || *text == '\0') return false;
    for (const char *c = text; *c != '\0'; ++c)
        if (digit_advance(*c) == 0) return false;
    return strlen(text) < RECOMP_HUD_TEXT_CHARS;
}

static int number_width720(const char *text, float scale)
{
    int width = 0;
    for (; *text != '\0'; ++text) width += (int)((float)digit_advance(*text) * scale);
    return width;
}

static bool draw_number(const char *text, int x, int y, const RecompHudTextStyle *style)
{
    const int width = number_width720(text, style->scale);
    const int line = (int)lrintf((float)font_line_height() * style->scale);
    int x16 = (int)((long)x * X_SCALE);
    int y16 = (int)((long)y * Y_SCALE);
    if (style->align == RECOMP_HUD_TEXT_CENTRE) x16 -= width * 8;
    else if (style->align == RECOMP_HUD_TEXT_RIGHT) x16 -= width * 16;
    if (style->valign == RECOMP_HUD_TEXT_CENTRE) y16 -= line * 8;
    else if (style->valign == RECOMP_HUD_TEXT_RIGHT) y16 -= line * 16;
    y16 -= (int)lrintf((float)DIGIT_RISE * style->scale / recomp_hud_text_scale);
    if (x16 < -32768 || x16 > 32767 || y16 < -32768 || y16 > 32767) return false;

    const uint32_t buffer = text_buffer;
    size_t n = 0u;
    for (; text[n] != '\0'; ++n) *recomp_memory(buffer + (uint32_t)n, 1u) = (uint8_t)text[n];
    *recomp_memory(buffer + (uint32_t)n, 1u) = 0u;

    kernel_call_guest(UI_STATE_RESET, NULL, 0u);
    put_u16(ORIGIN, (uint16_t)x16);
    put_u16(ORIGIN + 2u, (uint16_t)y16);
    *recomp_memory(SPRITE_MODE, 1u) = 2u;
    put_f32(ORIGIN + 0x10u, style->scale);
    put_f32(ORIGIN + 0x14u, style->scale);
    const uint32_t arguments[1] = {buffer};
    kernel_call_guest(SCORE_DIGITS, arguments, 1u);
    return true;
}

/* ---- Lettering ----------------------------------------------------------- */

static bool draw_text(const char *text, int x, int y, uint32_t colour, const RecompHudTextStyle *style)
{
    const uint32_t buffer = text_buffer;
    if (!put_ascii(buffer, text)) return false;

    int x16 = (int)((long)x * X_SCALE);
    int y16 = (int)((long)y * Y_SCALE);
    if (x16 < -32768 || x16 > 32767 || y16 < -32768 || y16 > 32767) return false;

    memset(recomp_memory(descriptor, DESCRIPTOR_BYTES), 0, DESCRIPTOR_BYTES);
    put_u16(descriptor + 0x00u, 0x20u);
    put_u16(descriptor + 0x02u, 0x108u);
    put_u32(descriptor + 0x04u, buffer);
    put_u16(descriptor + 0x08u, (uint16_t)x16);
    put_u16(descriptor + 0x0au, (uint16_t)y16);
    put_u32(descriptor + 0x0cu, colour);
    put_u32(descriptor + 0x10u, text_flags(style));
    /* +0x14 max width 0: the engine's own fit would rescale the run. */
    put_u16(descriptor + 0x14u, 0u);
    /* As ui_text_desc_init (0x6a590) leaves them: two fixed text-state bytes. */
    *recomp_memory(descriptor + 0x16u, 1u) = 0x40u;
    *recomp_memory(descriptor + 0x17u, 1u) = 0x30u;
    put_f32(descriptor + 0x18u, style->scale);
    put_f32(descriptor + 0x1cu, style->scale);

    const uint32_t arguments[2] = {descriptor, 0u};
    kernel_call_guest(UI_STATE_RESET, NULL, 0u);
    /* The engine keeps its fit width between calls; a leftover one from the
       game's own text would rescale this run. */
    put_f32(TEXT_FIT_WIDTH, 0.0f);
    kernel_call_guest(UI_TEXT_DRAW, arguments, 2u);
    return recomp_runtime.registers.eax != 0u;
}

/* ---- Drawing ------------------------------------------------------------ */

/* Plain VALUE runs are the game's score digits (white, as the info bar's);
   a coloured tone, other characters or numerals off use the lettering. */
static bool uses_digits(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    return style->numerals && tone == RECOMP_HUD_TEXT_VALUE && style->anchor_x == RECOMP_HUD_TEXT_ANCHOR_LEFT &&
        style->anchor_y == RECOMP_HUD_TEXT_ANCHOR_TOP && is_number(text);
}

static bool draw_run(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    if (text == NULL || *text == '\0' || !recomp_hud_text_ready()) return false;
    const uint32_t esp = recomp_runtime.registers.esp;
    state_save();
    const bool drawn = uses_digits(text, tone, style) ? draw_number(text, x, y, style)
                                                       : draw_text(text, x, y, tone_colour(style, tone), style);
    state_restore();
    recomp_runtime.registers.esp = esp;
    return drawn;
}

bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone,
    const RecompHudTextStyle *style)
{
    RecompHudTextStyle resolved;
    resolved_style(style, &resolved);
    return draw_run(text, x, y, tone, &resolved);
}

bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width,
    RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    RecompHudTextStyle resolved;
    if (label == NULL || value == NULL || *label == '\0' || *value == '\0') return false;
    resolved_style(style, &resolved);

    RecompHudTextStyle left = resolved;
    left.align = RECOMP_HUD_TEXT_LEFT;
    const bool label_drawn = draw_run(label, x, y, RECOMP_HUD_TEXT_LABEL, &left);

    RecompHudTextStyle right = resolved;
    right.align = RECOMP_HUD_TEXT_RIGHT;
    const bool value_drawn = draw_run(value, x + width, y, tone, &right);
    return label_drawn && value_drawn;
}

/* ---- Measurement -------------------------------------------------------- */

int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    RecompHudTextStyle resolved;
    if (text == NULL || *text == '\0' || !recomp_hud_text_ready()) return -1;
    resolved_style(style, &resolved);
    if (uses_digits(text, tone, &resolved))
        return (int)lrintf((float)number_width720(text, resolved.scale) * 8.0f / 9.0f);

    const uint32_t esp = recomp_runtime.registers.esp;
    const uint32_t buffer = text_buffer;
    if (!put_ascii(buffer, text)) return -1;
    memset(recomp_memory(measure_state, MEASURE_BYTES), 0, MEASURE_BYTES);
    put_u32(measure_state + 0x00u, 0u);  /* charset 0 */
    put_u32(measure_state + 0x04u, buffer);
    *recomp_memory(measure_state + 0x09u, 1u) = 0u; /* not uniform: scale x only */
    *recomp_memory(measure_state + 0x0au, 1u) = 1u; /* kerning, as flags bit 12 */
    uint32_t argument;
    memcpy(&argument, &resolved.scale, sizeof argument);
    const uint32_t arguments[2] = {measure_state, argument};
    kernel_call_guest(UI_TEXT_MEASURE, arguments, 2u);
    recomp_runtime.registers.esp = esp;
    const unsigned top = recomp_runtime.fpu_top;
    const float width720 = (float)recomp_runtime.fpu_stack[top];
    recomp_runtime.fpu_top = (top + 1u) & 7u;
    if (!(width720 > 0.0f)) return 0;
    return (int)lrintf(width720 * 8.0f / 9.0f);
}

int recomp_hud_text_height(float scale)
{
    const int line = font_line_height();
    if (line <= 0) return -1;
    if (!(scale > 0.0f)) scale = recomp_hud_text_scale;
    return (int)lrintf((float)line * scale * 8.0f / 9.0f);
}

/* ---- Demo --------------------------------------------------------------- */

static const struct {
    const char *label, *value;
    RecompHudTextTone tone;
} DEMO_LINES[] = {
    {"FRAMES", "+3", RECOMP_HUD_TEXT_POSITIVE},
    {"ADV", "-7", RECOMP_HUD_TEXT_NEGATIVE},
    {"Total", "40", RECOMP_HUD_TEXT_VALUE},
    {"Revision", "100%", RECOMP_HUD_TEXT_VALUE},
};

static void demo_draw(void)
{
    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    const int line = recomp_hud_text_height(style.scale);
    int y = 372; /* bottom right, clear of Sparring's info bar and the fighters */
    for (size_t i = 0u; i < sizeof DEMO_LINES / sizeof DEMO_LINES[0]; ++i) {
        if (recomp_hud_text_row(DEMO_LINES[i].label, DEMO_LINES[i].value, 470, y, 150,
                DEMO_LINES[i].tone, &style))
            ++demo_draws;
        y += line > 0 ? line + 2 : 16;
    }
}

/* The game's 2D list flush: queue the demo's lines into layer 3 just before
   the flush draws it, once per presented frame, then run the game's flush.
   Every scene that draws 2D passes through here, fights and menus alike. */
static void list_draw(void)
{
    const uint32_t frame = recomp_d3d8_swap_counter();
    if (demo && frame != *recomp_memory_u32(demo_mark)) {
        *recomp_memory_u32(demo_mark) = frame;
        demo_draws = 0u;
        /* Sparring and Training only (the demo compares with their info bar);
           RECOMP_GAME_HUD_TEXT_DEMO=2 draws in every scene for testing. */
        const unsigned mode = *recomp_memory(BATTLE_MODE, 1u);
        if (recomp_hud_text_ready() && (demo_everywhere || mode == 9u || mode == 10u)) demo_draw();
        if (frame % 60u == 0u) { /* by the counter, so a replayed frame logs as the first run did */
            fprintf(stderr, "recomp game hud text: demo frame %u battle %u font line %d height %d "
                "width(Revision) %d draws %u\n", frame, (unsigned)*recomp_memory(BATTLE_MODE, 1u),
                font_line_height(), recomp_hud_text_height(recomp_hud_text_scale),
                recomp_hud_text_width("Revision", RECOMP_HUD_TEXT_LABEL, NULL), demo_draws);
        }
    }
    sub_000B0600();
}

void recomp_game_hud_text_install(void)
{
    text_buffer = recomp_runner_alloc(2u * RECOMP_HUD_TEXT_CHARS, 4u);
    descriptor = recomp_runner_alloc(DESCRIPTOR_BYTES, 4u);
    measure_state = recomp_runner_alloc(MEASURE_BYTES, 4u);
    demo_mark = recomp_runner_alloc(4u, 4u);
    *recomp_memory_u32(demo_mark) = 0xffffffffu;
    demo_draws = 0u;
    const char *value = getenv("RECOMP_GAME_HUD_TEXT_DEMO");
    demo = value != NULL && *value != '\0' && strcmp(value, "0") != 0;
    demo_everywhere = demo && strcmp(value, "2") == 0;
    fprintf(stderr, "recomp game hud text: installed%s\n",
        demo_everywhere ? ", demo on in every scene" : demo ? ", demo on in Sparring" : "");
}

RecompFunction recomp_game_hud_text_lookup_manual(uint32_t guest_address)
{
    if (guest_address == UI_LIST_DRAW && demo) return list_draw;
    return NULL;
}
