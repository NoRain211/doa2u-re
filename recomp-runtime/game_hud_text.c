/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_hud_text.h"
#include "d3d8_adapter.h"
#include "kernel_abi.h"
#include "live_session.h"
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
 * kerning, bit 15 uniform scale after a fit, bits 16-23 the 2D layer, bits
 * 24-27 the font style, bit 28 must be set or nothing is drawn and bit 29
 * turns off the '@' and ']' escapes (ui_text_parse_escape, 0xacea0), so the
 * text prints as written. The glyphs come from the system font and are queued
 * by ui_draw_sprite (0xb1060) into the game's 2D list, which ui_sprite_list_draw
 * (0xb0600) flushes. Its numbers ("40", "100", "%") go through the score-digit
 * routine (0xbb370, 0xbaf70): one sprite per character (digits, + - % . / ' "),
 * each advancing int(width x scale) px (14 for digits, % + -; 12 for /; 10 for
 * . and "; 8 for '), left to right from the origin (0x8a0980) in white. A
 * number is right-aligned by padding it with spaces ("%3d", 0x442144), which
 * advance as a digit does.
 *
 * The caller picks one or the other (RecompHudTextFace). The text is queued
 * into the same list the game flushes, so Direct3D 11 and SDL_GPU all get it
 * through one path and it follows the game's HUD scaling and widescreen
 * placement. */

enum {
    UI_TEXT_DRAW = 0x000b20b0u,     /* int ui_draw_text(desc, continuation) */
    UI_TEXT_MEASURE = 0x000aef60u,  /* float ui_text_measure_width(state, scale) */
    UI_STATE_RESET = 0x0006baa0u,   /* void ui_draw_state_reset(void) */
    UI_LIST_DRAW = 0x000b0600u,     /* void ui_sprite_list_draw(void) */
    UI_SPRITE_DRAW = 0x000b1060u,   /* int ui_draw_sprite(desc) */
    SCORE_DIGITS = 0x000bb370u,     /* int draw_score_digits(const char *) */
    UI_INIT_PENDING = 0x0068ebd4u,  /* u32 g_ui_init_pending: 1 until ui_system_init (0xafa10) has run */
    CHARSET_FONT_LINE = 0x0088eec0u, /* per-charset 12-byte metrics; ui_system_init sets charset 0's line height */
    TEXT_FIT_WIDTH = 0x008a0910u,   /* float the engine keeps between text calls */
    BATTLE_MODE = 0x0087cfa0u,      /* u8: 9 and 10 are Sparring and Training */
    ORIGIN = 0x008a0980u,           /* i16 x, y: the 2D draw origin, 1/16 px */
    SPRITE_SCALE_X = 0x008a0990u,   /* g_ui_sprite_scale_x: the score digits read it, then y at +4 */
    SPRITE_MODE = 0x008a0998u,      /* u8 g_ui_sprite_mode: the info bar sets 2 for its digits */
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

/* ---- What a guest call or a drawn frame touches -------------------------- */

/* Below ESP the text engine's frames hold text-dependent bytes that game code
   may read back as leftover stack, so every guest call this module makes
   runs with that span saved and restored. The text engine, score digits and
   width measure reach 212 bytes below ESP (measured with a canary fill). */
enum { STACK_SPAN = 0x800u };

/* The 2D draw state ui_draw_state_reset (0x6baa0) and the text engine rewrite,
   kept so a run drawn in the middle of a game page leaves that page's state as
   it was. The sprite queue (tail 0x8a0754, nodes) is not here: restoring it
   per run would rewind the queue over the runs just drawn. It is put back
   once, after the flush (frame_close). */
#define HUD_TEXT_STATE_ENTRIES(X) \
    X(0x0088ee90u, 8u)    /* clip */ \
    X(0x0088eeb0u, 8u)    /* text scale */ \
    X(0x0089c058u, 4u) \
    X(0x008a017cu, 4u) \
    X(0x008a0758u, 4u)    /* clip depth: the reset zeroes it and the sprite size reads it */ \
    X(0x008a0910u, 4u)    /* text fit width */ \
    X(0x008a0938u, 8u) \
    X(0x008a0980u, 0x24u) /* origin, size, scale, mode, viewport, flip */ \
    X(0x00692250u, 0x24u) /* the score digits' own state: draw_score_digits keeps its text pointer there */

#define HUD_TEXT_STATE_ITEM(at, size) {at, size},
static const struct { uint32_t at, size; } STATE[] = {
    HUD_TEXT_STATE_ENTRIES(HUD_TEXT_STATE_ITEM)
};
#undef HUD_TEXT_STATE_ITEM
#define HUD_TEXT_STATE_SIZE(at, size) + (size)
enum { STATE_BYTES = 0u HUD_TEXT_STATE_ENTRIES(HUD_TEXT_STATE_SIZE) };
#undef HUD_TEXT_STATE_SIZE
#undef HUD_TEXT_STATE_ENTRIES

/* The sprite queue: entries are built at the tail (0x8a0754) up to 0x89bed8,
   list nodes (0x89c178..0x8a0178) and the nodes' list heads and the text
   engine's variables (to 0x8a01e0) sit after it, each layer's tail pointer at
   0x8a0940 and the newline alignment's scratch at 0x8a0e9c. The flush only
   reads them, so a frame's text is queued, flushed and then rolled back. */
enum {
    QUEUE_FIRST = 0x0088eed8u,
    QUEUE_END = 0x0089bed8u,
    LISTS_END = 0x008a01e0u,
    QUEUE_TAIL = 0x008a0754u,
    LAYER_TAILS = 0x008a0940u,
    LAYER_TAILS_BYTES = 0x28u,
    NEWLINE_SCRATCH = 0x008a0e9cu,
};

typedef struct Context {
    RecompRegisters registers;
    RecompFpuContext fpu;
} Context;

static uint8_t saved_state[STATE_BYTES];
static uint8_t saved_stack[STACK_SPAN];
static uint8_t saved_lists[LISTS_END - QUEUE_FIRST];
static uint8_t saved_tail[4], saved_layers[LAYER_TAILS_BYTES], saved_newline[4];

/* The frame being drawn into: open from the first callback to the end of the
   flush. */
static struct {
    bool open;
    uint32_t tail;
} frame;

/* Everything a run writes lives in guest memory. One text buffer is reused by
   every run; the frame mark makes a rewound frame draw again. */
static uint32_t text_buffer;    /* RECOMP_HUD_TEXT_CHARS UTF-16 units */
static uint32_t descriptor;     /* the ui_draw_text descriptor */
static uint32_t measure_state;  /* ui_text_measure_width's font run */
static uint32_t frame_mark;     /* u32: the frame the callbacks last drew in */

static RecompHudTextDrawFn draws[RECOMP_HUD_TEXT_MAX_DRAWS];
static size_t draw_count;

static bool demo_everywhere, demo_host_text;
static unsigned demo_draws;

/* ---- Guest helpers ------------------------------------------------------ */

static uint16_t get_u16(uint32_t at) { uint16_t v; memcpy(&v, recomp_memory_fast(at, 2u), 2u); return v; }
static void put_u16(uint32_t at, uint16_t v) { memcpy(recomp_memory_fast(at, 2u), &v, 2u); }
static void put_u32(uint32_t at, uint32_t v) { memcpy(recomp_memory_fast(at, 4u), &v, 4u); }
static void put_f32(uint32_t at, float v) { memcpy(recomp_memory_fast(at, 4u), &v, 4u); }

static void context_save(Context *context)
{
    context->registers = recomp_runtime.registers;
    recomp_fpu_context_save(&context->fpu);
}

static void context_restore(const Context *context)
{
    recomp_runtime.registers = context->registers;
    recomp_fpu_context_restore(&context->fpu);
}

/* kernel_call_guest with the stack below ESP put back afterwards. */
static void guest_call(uint32_t address, const uint32_t *arguments, unsigned count)
{
    const uint32_t esp = recomp_runtime.registers.esp;
    memcpy(saved_stack, recomp_memory_fast(esp - STACK_SPAN, STACK_SPAN), STACK_SPAN);
    kernel_call_guest(address, arguments, count);
    memcpy(recomp_memory_fast(esp - STACK_SPAN, STACK_SPAN), saved_stack, STACK_SPAN);
}

static void state_save(void)
{
    size_t offset = 0u;
    for (size_t i = 0u; i < sizeof STATE / sizeof STATE[0]; ++i) {
        memcpy(saved_state + offset, recomp_memory_fast(STATE[i].at, STATE[i].size), STATE[i].size);
        offset += STATE[i].size;
    }
}

static void state_restore(void)
{
    size_t offset = 0u;
    for (size_t i = 0u; i < sizeof STATE / sizeof STATE[0]; ++i) {
        memcpy(recomp_memory_fast(STATE[i].at, STATE[i].size), saved_state + offset, STATE[i].size);
        offset += STATE[i].size;
    }
}

/* False while no 2D list is being built (a null or odd tail). */
static bool frame_open(void)
{
    const uint32_t tail = *recomp_memory_u32(QUEUE_TAIL);
    frame.open = false;
    if (tail < QUEUE_FIRST || tail >= QUEUE_END) return false;
    frame.tail = tail;
    memcpy(saved_lists, recomp_memory_fast(tail, LISTS_END - tail), LISTS_END - tail);
    memcpy(saved_tail, recomp_memory_fast(QUEUE_TAIL, 4u), 4u);
    memcpy(saved_layers, recomp_memory_fast(LAYER_TAILS, LAYER_TAILS_BYTES), LAYER_TAILS_BYTES);
    memcpy(saved_newline, recomp_memory_fast(NEWLINE_SCRATCH, 4u), 4u);
    frame.open = true;
    return true;
}

static void frame_close(void)
{
    if (!frame.open) return;
    memcpy(recomp_memory_fast(frame.tail, LISTS_END - frame.tail), saved_lists, LISTS_END - frame.tail);
    memcpy(recomp_memory_fast(QUEUE_TAIL, 4u), saved_tail, 4u);
    memcpy(recomp_memory_fast(LAYER_TAILS, LAYER_TAILS_BYTES), saved_layers, LAYER_TAILS_BYTES);
    memcpy(recomp_memory_fast(NEWLINE_SCRATCH, 4u), saved_newline, 4u);
    frame.open = false;
}

/* The font metrics the engine reads for line height and vertical alignment:
   u16 line height at 0x88eec0 for charset 0, in pixels at scale 1. */
static int font_line_height(void) { return (int)get_u16(CHARSET_FONT_LINE); }

/* Zero in the executable's data; ui_system_init writes it and clears the
   pending flag, which starts as 1. */
bool recomp_hud_text_ready(void)
{
    return *recomp_memory_u32(UI_INIT_PENDING) == 0u && font_line_height() > 0;
}

/* Printable ASCII becomes the same UTF-16 code point; a newline keeps its
   meaning, a UTF-8 sequence or a control character reads as one '?'. Text
   past the buffer is cut. */
static bool put_ascii(uint32_t buffer, const char *text)
{
    size_t n = 0u;
    if (text == NULL) return false;
    for (const unsigned char *c = (const unsigned char *)text; *c != '\0' && n < RECOMP_HUD_TEXT_CHARS - 1u; ++c) {
        uint16_t value = '?';
        if (*c == '\n') value = 10u;
        else if (*c >= 0x20u && *c <= 0x7eu) value = *c;
        else if (*c >= 0xc0u) {
            while ((c[1] & 0xc0u) == 0x80u) ++c;
        }
        put_u16(buffer + 2u * (uint32_t)n, value);
        ++n;
    }
    put_u16(buffer + 2u * (uint32_t)n, 0u);
    return n != 0u;
}

/* ---- Registration ------------------------------------------------------- */

bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw)
{
    if (draw == NULL) return false;
    for (size_t i = 0u; i < draw_count; ++i)
        if (draws[i] == draw) return true;
    if (draw_count == RECOMP_HUD_TEXT_MAX_DRAWS) return false;
    draws[draw_count++] = draw;
    return true;
}

void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw)
{
    for (size_t i = 0u; i < draw_count; ++i) {
        if (draws[i] != draw) continue;
        for (; i + 1u < draw_count; ++i) draws[i] = draws[i + 1u];
        --draw_count;
        return;
    }
}

/* ---- Style -------------------------------------------------------------- */

void recomp_hud_text_style(RecompHudTextStyle *style)
{
    if (style == NULL) return;
    *style = (RecompHudTextStyle){
        RECOMP_HUD_TEXT_ARGB_LABEL, RECOMP_HUD_TEXT_ARGB_VALUE,
        RECOMP_HUD_TEXT_ARGB_POSITIVE, RECOMP_HUD_TEXT_ARGB_NEGATIVE,
        recomp_hud_text_scale, RECOMP_HUD_TEXT_LAYER,
        RECOMP_HUD_TEXT_LEFT, RECOMP_HUD_TEXT_TOP,
        RECOMP_HUD_TEXT_ANCHOR_LEFT, RECOMP_HUD_TEXT_ANCHOR_TOP, RECOMP_HUD_TEXT_LETTERS};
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

/* The engine's alignment byte plus its fixed font state, as the game's own
   text sets it: Sparring's flags 0x30031100 and 0x30031102 are layer 3,
   kerning (bit 12), English (bit 8), no escapes (bit 29), the enable bit
   (bit 28) and the alignment byte. Bit 15 (uniform scale after a fit) stays
   off as there: a run's max width is 0 and its fit width is cleared, so no
   fit rescales it. */
static uint32_t text_flags(const RecompHudTextStyle *style)
{
    const unsigned align = style->align < 3u ? style->align : RECOMP_HUD_TEXT_LEFT;
    const unsigned valign = style->valign < 3u ? style->valign : RECOMP_HUD_TEXT_TOP;
    const unsigned anchor_x = style->anchor_x < 3u ? style->anchor_x : RECOMP_HUD_TEXT_ANCHOR_LEFT;
    const unsigned anchor_y = style->anchor_y < 3u ? style->anchor_y : RECOMP_HUD_TEXT_ANCHOR_TOP;
    const uint32_t byte0 = (uint32_t)(align | valign << 2 | anchor_x << 4 | anchor_y << 6);
    const uint32_t layer = (style->layer <= 9u ? style->layer : RECOMP_HUD_TEXT_LAYER) << 16;
    return 0x30000000u /* enabled, no escapes */ | 0x00001000u | 0x00000100u /* English */ | layer | byte0;
}

/* ---- Score digits -------------------------------------------------------- */

/* Width in 720-layer pixels of a character in the score digits, 0 for one the
   routine does not draw. */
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

static bool digits_fit(const RecompHudTextStyle *style)
{
    return style->anchor_x == RECOMP_HUD_TEXT_ANCHOR_LEFT && style->anchor_y == RECOMP_HUD_TEXT_ANCHOR_TOP;
}

static int number_width720(const char *text, float scale)
{
    int width = 0;
    for (; *text != '\0'; ++text) width += (int)((float)digit_advance(*text) * scale);
    return width;
}

static bool draw_number(const char *text, int x, int y, const RecompHudTextStyle *style)
{
    if (!is_number(text) || !digits_fit(style)) return false;
    const int width = number_width720(text, style->scale);
    const int line = (int)lrintf((float)font_line_height() * style->scale);
    int x16 = (int)((long)x * X_SCALE);
    int y16 = (int)((long)y * Y_SCALE);
    if (style->align == RECOMP_HUD_TEXT_CENTRE) x16 -= width * 8;
    else if (style->align == RECOMP_HUD_TEXT_RIGHT) x16 -= width * 16;
    if (style->valign == RECOMP_HUD_TEXT_MIDDLE) y16 -= line * 8;
    else if (style->valign == RECOMP_HUD_TEXT_BOTTOM) y16 -= line * 16;
    y16 -= (int)lrintf((float)DIGIT_RISE * style->scale / recomp_hud_text_scale);
    if (x16 < -32768 || x16 > 32767 || y16 < -32768 || y16 > 32767) return false;

    const uint32_t buffer = text_buffer;
    size_t n = 0u;
    for (; text[n] != '\0'; ++n) *recomp_memory_fast(buffer + (uint32_t)n, 1u) = (uint8_t)text[n];
    *recomp_memory_fast(buffer + (uint32_t)n, 1u) = 0u;

    guest_call(UI_STATE_RESET, NULL, 0u);
    put_u16(ORIGIN, (uint16_t)x16);
    put_u16(ORIGIN + 2u, (uint16_t)y16);
    *recomp_memory_fast(SPRITE_MODE, 1u) = 2u;
    put_f32(SPRITE_SCALE_X, style->scale);
    put_f32(SPRITE_SCALE_X + 4u, style->scale);
    const uint32_t arguments[1] = {buffer};
    guest_call(SCORE_DIGITS, arguments, 1u);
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

    memset(recomp_memory_fast(descriptor, DESCRIPTOR_BYTES), 0, DESCRIPTOR_BYTES);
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
    *recomp_memory_fast(descriptor + 0x16u, 1u) = 0x40u;
    *recomp_memory_fast(descriptor + 0x17u, 1u) = 0x30u;
    put_f32(descriptor + 0x18u, style->scale);
    put_f32(descriptor + 0x1cu, style->scale);

    const uint32_t arguments[2] = {descriptor, 0u};
    guest_call(UI_STATE_RESET, NULL, 0u);
    /* The engine keeps its fit width between calls; a leftover one from the
       game's own text would rescale this run. */
    put_f32(TEXT_FIT_WIDTH, 0.0f);
    guest_call(UI_TEXT_DRAW, arguments, 2u);
    return recomp_runtime.registers.eax != 0u;
}

/* ---- Drawing ------------------------------------------------------------ */

static bool draw_run(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    if (text == NULL || *text == '\0' || !frame.open || !recomp_hud_text_ready()) return false;
    Context context;
    context_save(&context);
    state_save();
    const bool drawn = style->face == RECOMP_HUD_TEXT_DIGITS ? draw_number(text, x, y, style)
                                                            : draw_text(text, x, y, tone_colour(style, tone), style);
    state_restore();
    context_restore(&context); /* ESP, EAX and the rest as the caller left them */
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
    const bool has_label = label != NULL && *label != '\0', has_value = value != NULL && *value != '\0';
    if (!has_label && !has_value) return false;
    resolved_style(style, &resolved);
    if (width < 0) width = 0;

    /* Offsets run in screen direction from the anchor's origin, so a right
       anchor, whose x grows leftward, mirrors them. */
    const int sign = resolved.anchor_x == RECOMP_HUD_TEXT_ANCHOR_RIGHT ? -1 : 1;
    const int shift = resolved.align == RECOMP_HUD_TEXT_CENTRE ? width / 2
                    : resolved.align == RECOMP_HUD_TEXT_RIGHT ? width : 0;
    const int left = sign * x - shift;
    const int right = left + width;

    bool drawn = true;
    RecompHudTextStyle part = resolved;
    if (has_label) {
        part.align = RECOMP_HUD_TEXT_LEFT;
        part.face = RECOMP_HUD_TEXT_LETTERS;
        drawn = draw_run(label, sign * left, y, RECOMP_HUD_TEXT_LABEL, &part) && drawn;
    }
    if (has_value) {
        part.align = RECOMP_HUD_TEXT_RIGHT;
        part.face = resolved.face;
        drawn = draw_run(value, sign * right, y, tone, &part) && drawn;
    }
    return drawn;
}

/* The pause menu's sprite descriptor (fight_menu.c): 0x20 type, 0x101 mode,
   the id, 1/16 px position at +0xc, flags at +0x10 (0x10000000, the layer in
   the low byte, unlike the text's bits 16-23), scales at +0x14, colour at +0x1c.
   ui_draw_sprite returns the queued entry pointer, or 0 if the 2D queue or
   node pool is full. */
bool recomp_hud_sprite_draw_ex(uint32_t sprite_id, int x, int y,
    float scale_x, float scale_y, uint32_t argb, uint8_t layer)
{
    const int64_t x16 = (int64_t)x * X_SCALE, y16 = (int64_t)y * Y_SCALE;
    if (!frame.open || !recomp_hud_text_ready() || descriptor == 0u) return false;
    if (x16 < INT16_MIN || x16 > INT16_MAX || y16 < INT16_MIN || y16 > INT16_MAX) return false;
    if (!(scale_x > 0.0f)) scale_x = 1.0f;
    if (!(scale_y > 0.0f)) scale_y = 1.0f;
    const uint32_t clamped_layer = layer <= 9u ? layer : RECOMP_HUD_TEXT_LAYER;
    Context context;
    context_save(&context);
    state_save();
    memset(recomp_memory(descriptor, DESCRIPTOR_BYTES), 0, DESCRIPTOR_BYTES);
    put_u16(descriptor + 0x00u, 0x20u);
    put_u16(descriptor + 0x02u, 0x101u);
    put_u32(descriptor + 0x04u, sprite_id);
    put_u16(descriptor + 0x0cu, (uint16_t)(int16_t)x16);
    put_u16(descriptor + 0x0eu, (uint16_t)(int16_t)y16);
    put_u32(descriptor + 0x10u, 0x10000000u | clamped_layer);
    put_f32(descriptor + 0x14u, scale_x);
    put_f32(descriptor + 0x18u, scale_y);
    put_u32(descriptor + 0x1cu, argb);
    guest_call(UI_STATE_RESET, NULL, 0u);
    const uint32_t arguments[1] = {descriptor};
    guest_call(UI_SPRITE_DRAW, arguments, 1u);
    const bool drawn = recomp_runtime.registers.eax != 0u;
    state_restore();
    context_restore(&context);
    return drawn;
}

bool recomp_hud_sprite_draw(uint32_t sprite_id, int x, int y)
{
    return recomp_hud_sprite_draw_ex(sprite_id, x, y, 1.0f, 1.0f, 0xffffffffu, RECOMP_HUD_TEXT_LAYER);
}

/* ---- Measurement -------------------------------------------------------- */

int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    RecompHudTextStyle resolved;
    (void)tone;
    if (text == NULL || *text == '\0' || !recomp_hud_text_ready()) return -1;
    resolved_style(style, &resolved);
    if (resolved.face == RECOMP_HUD_TEXT_DIGITS) {
        if (!is_number(text)) return -1;
        return (int)lrintf((float)number_width720(text, resolved.scale) * 8.0f / 9.0f);
    }

    const uint32_t buffer = text_buffer;
    if (!put_ascii(buffer, text)) return -1;
    Context context;
    context_save(&context);
    /* Outside a frame nothing later rolls the queue back, so close one here. */
    const bool own_frame = !frame.open && frame_open();
    state_save();
    memset(recomp_memory_fast(measure_state, MEASURE_BYTES), 0, MEASURE_BYTES);
    put_u32(measure_state + 0x00u, 0u);  /* charset 0 */
    put_u32(measure_state + 0x04u, buffer);
    *recomp_memory_fast(measure_state + 0x09u, 1u) = 0u; /* not the alternate space width */
    *recomp_memory_fast(measure_state + 0x0au, 1u) = 1u; /* kerning, as flags bit 12 */
    *recomp_memory_fast(measure_state + 0x0bu, 1u) = 1u; /* no escapes, as flags bit 29 */
    uint32_t argument;
    memcpy(&argument, &resolved.scale, sizeof argument);
    const uint32_t arguments[2] = {measure_state, argument};
    guest_call(UI_TEXT_MEASURE, arguments, 2u);
    const float width720 = (float)recomp_runtime.fpu_stack[recomp_runtime.fpu_top & 7u];
    state_restore();
    if (own_frame) frame_close();
    context_restore(&context); /* pops the result off the x87 stack */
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
    RecompHudTextFace face;
} DEMO_LINES[] = {
    {"FRAMES", "+3", RECOMP_HUD_TEXT_POSITIVE, RECOMP_HUD_TEXT_LETTERS},
    {"ADV", "-7", RECOMP_HUD_TEXT_NEGATIVE, RECOMP_HUD_TEXT_LETTERS},
    {"Total", "40", RECOMP_HUD_TEXT_VALUE, RECOMP_HUD_TEXT_DIGITS},
    {"Revision", "100%", RECOMP_HUD_TEXT_VALUE, RECOMP_HUD_TEXT_DIGITS},
};

static void demo_draw(void)
{
    const unsigned mode = *recomp_memory_fast(BATTLE_MODE, 1u);
    /* Sparring and Training only (the demo compares with their info bar). */
    if (!demo_everywhere && mode != 9u && mode != 10u) return;
    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    const int line = recomp_hud_text_height(style.scale);
    const int step = line > 0 ? line + 2 : 16;
    int y = 372; /* bottom right, clear of Sparring's info bar and the fighters */
    demo_draws = 0u;
    for (size_t i = 0u; i < sizeof DEMO_LINES / sizeof DEMO_LINES[0]; ++i) {
        style.face = DEMO_LINES[i].face;
        if (recomp_hud_text_row(DEMO_LINES[i].label, DEMO_LINES[i].value, 470, y, 150,
                DEMO_LINES[i].tone, &style))
            ++demo_draws;
        y += step;
    }
    if (demo_host_text) {
        /* Host state a rewind does not restore: the text differs between a
           frame's first run and its replay. */
        static unsigned host_counter;
        char text[RECOMP_HUD_TEXT_CHARS];
        snprintf(text, sizeof text, "HOST %u @w1 ]", host_counter++);
        style.face = RECOMP_HUD_TEXT_LETTERS;
        if (recomp_hud_text_draw(text, 470, y, RECOMP_HUD_TEXT_LABEL, &style)) ++demo_draws;
        y += step;
        /* Every printable ASCII character, to see which ones the font lacks. */
        static const char *const ASCII[] = {" !\"#$%&'()*+,-./0123456789:;<=>?@", "ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_",
            "`abcdefghijklmnopqrstuvwxyz{|}~"};
        for (size_t i = 0u; i < sizeof ASCII / sizeof ASCII[0]; ++i)
            if (recomp_hud_text_draw(ASCII[i], 20, 110 + (int)i * step, RECOMP_HUD_TEXT_LABEL, &style)) ++demo_draws;
        style.align = RECOMP_HUD_TEXT_RIGHT;
        style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
        style.anchor_y = RECOMP_HUD_TEXT_ANCHOR_BOTTOM;
        style.valign = RECOMP_HUD_TEXT_BOTTOM;
        if (recomp_hud_text_row("ANCHOR", "BR", 20, 4, 130, RECOMP_HUD_TEXT_POSITIVE, &style)) ++demo_draws;
    }
    const uint32_t swaps = recomp_d3d8_swap_counter();
    if (swaps % 60u == 0u) { /* by the counter, so a replayed frame logs as the first run did */
        fprintf(stderr, "recomp game hud text: demo frame %u battle %u font line %d height %d "
            "width(Revision) %d draws %u\n", swaps, mode, font_line_height(),
            recomp_hud_text_height(recomp_hud_text_scale),
            recomp_hud_text_width("Revision", RECOMP_HUD_TEXT_LABEL, NULL), demo_draws);
    }
}

/* ---- The flush hook ----------------------------------------------------- */

/* Rollback session state lives in netplay_session.cpp. Targets that link this
   module without a rollback session never skip hidden draws. */
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_skip_hidden_draw=_recomp_live_skip_hidden_draw_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_skip_hidden_draw=recomp_live_skip_hidden_draw_unbound")
#endif
bool recomp_live_skip_hidden_draw_unbound(void) { return false; }
#else
__attribute__((weak)) bool recomp_live_skip_hidden_draw(void) { return false; }
#endif

/* The game's 2D list flush: run the draw callbacks once per presented frame
   into the list just before the flush draws it, then the game's flush, then
   put the list back. Every scene that draws 2D passes through here, fights
   and menus alike. With no callback it is the flush alone. */
static void list_draw(void)
{
    if (recomp_live_skip_hidden_draw()) {
        recomp_runtime.registers.esp += 4u;
        return;
    }
    const uint32_t swaps = recomp_d3d8_swap_counter();
    if (draw_count != 0u && swaps != *recomp_memory_u32(frame_mark)) {
        *recomp_memory_u32(frame_mark) = swaps;
        if (frame_open()) {
            for (size_t i = 0u; i < draw_count; ++i) draws[i]();
        }
        sub_000B0600();
        frame_close();
        return;
    }
    sub_000B0600();
}

void recomp_game_hud_text_install(void)
{
    text_buffer = recomp_runner_alloc(2u * RECOMP_HUD_TEXT_CHARS, 4u);
    descriptor = recomp_runner_alloc(DESCRIPTOR_BYTES, 4u);
    measure_state = recomp_runner_alloc(MEASURE_BYTES, 4u);
    frame_mark = recomp_runner_alloc(4u, 4u);
    *recomp_memory_u32(frame_mark) = 0xffffffffu;
    frame.open = false;
    demo_draws = 0u;
    const char *value = getenv("RECOMP_GAME_HUD_TEXT_DEMO");
    const bool demo = value != NULL && *value != '\0' && strcmp(value, "0") != 0;
    demo_everywhere = demo && (strcmp(value, "2") == 0 || strcmp(value, "3") == 0);
    demo_host_text = demo && strcmp(value, "3") == 0;
    if (demo) recomp_hud_text_add_draw(demo_draw);
    else recomp_hud_text_remove_draw(demo_draw);
    fprintf(stderr, "recomp game hud text: installed%s\n",
        demo_host_text ? ", demo on in every scene with host text"
        : demo_everywhere ? ", demo on in every scene" : demo ? ", demo on in Sparring" : "");
}

RecompFunction recomp_game_hud_text_lookup_manual(uint32_t guest_address)
{
    return guest_address == UI_LIST_DRAW ? list_draw : NULL;
}
