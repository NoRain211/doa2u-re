/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_hud_text.h"
#include "d3d8_adapter.h"
#include "runtime.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The HUD text module's layout, colour and measurement contract, against a
   synthetic guest: the game's text engine (0xb20b0), score digits (0xbb370),
   state reset (0x6baa0) and width measure (0xaef60) are replaced by recorders,
   and the font metrics at 0x88eec0 are what make the font "loaded". */

enum {
    STACK = 0x00100000u,
    RUNNER = 0x03f00000u,
    RUNNER_SIZE = 0x00010000u,
    DATA = 0x00880000u,
    DATA_SIZE = 0x00040000u,
    BATTLE = 0x0087cfa0u,
    UI_TEXT_DRAW = 0x000b20b0u,
    UI_TEXT_MEASURE = 0x000aef60u,
    UI_STATE_RESET = 0x0006baa0u,
    SCORE_DIGITS = 0x000bb370u,
    FONT_LINE = 0x0088eec0u,
    ORIGIN = 0x008a0980u,
    SPRITE_MODE = 0x008a0998u,
};

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint8_t stack[0x4000];
static uint8_t runner[RUNNER_SIZE];
static uint8_t data[DATA_SIZE];

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= STACK && address + width <= STACK + sizeof stack) return stack + (address - STACK);
    if (address >= RUNNER && address + width <= RUNNER + sizeof runner) return runner + (address - RUNNER);
    if (address >= DATA && address + width <= DATA + sizeof data) return data + (address - DATA);
    fprintf(stderr, "unexpected guest access %08x\n", address);
    abort();
}
uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

uint32_t recomp_runner_alloc(uint32_t size, uint32_t alignment)
{
    static uint32_t cursor;
    const uint32_t start = (cursor + alignment - 1u) & ~(alignment - 1u);
    if (start + size > RUNNER_SIZE) abort();
    cursor = start + size;
    return RUNNER + start;
}

uint32_t recomp_d3d8_swap_counter(void) { return 0u; }
void sub_000B0600(void) {}

/* ---- Recorded guest calls ---------------------------------------------- */

typedef struct Draw {
    int digits;          /* 1: the score digits, 0: the lettering */
    char text[128];
    int x, y;            /* lettering: descriptor; digits: origin, both 1/16 px */
    uint32_t colour, flags;
    float scale;
    unsigned mode;
} Draw;
static Draw draws[64];
static unsigned draw_count;
static unsigned resets;

static void read_text(uint32_t address, char *out)
{
    size_t n = 0u;
    for (; n + 1u < 128u; ++n) {
        uint16_t value;
        memcpy(&value, recomp_memory(address + 2u * (uint32_t)n, 2u), 2u);
        if (value == 0u) break;
        out[n] = value < 0x80u ? (char)value : '?';
    }
    out[n] = '\0';
}

void recomp_dispatch_indirect_site(uint32_t guest_address, uint32_t saved_esp, const char *site, int line)
{
    (void)site;
    (void)line;
    (void)saved_esp;
    const uint32_t argument = recomp_runtime.registers.esp + 4u;
    if (guest_address == UI_STATE_RESET) {
        ++resets;
        /* The real reset zeroes the origin and mode; the module must put its own back. */
        memset(recomp_memory(ORIGIN, 0x22u), 0, 0x22u);
        recomp_runtime.registers.eax = 0u;
        return;
    }
    if (guest_address == UI_TEXT_DRAW) {
        const uint32_t descriptor = *recomp_memory_u32(argument);
        if (draw_count >= sizeof draws / sizeof draws[0]) abort();
        Draw *draw = &draws[draw_count++];
        draw->digits = 0;
        read_text(*recomp_memory_u32(descriptor + 0x04u), draw->text);
        draw->x = (int16_t)*recomp_memory_u16(descriptor + 0x08u);
        draw->y = (int16_t)*recomp_memory_u16(descriptor + 0x0au);
        draw->colour = *recomp_memory_u32(descriptor + 0x0cu);
        draw->flags = *recomp_memory_u32(descriptor + 0x10u);
        memcpy(&draw->scale, recomp_memory(descriptor + 0x18u, 4u), 4u);
        recomp_runtime.registers.eax = 1u;
        return;
    }
    if (guest_address == SCORE_DIGITS) {
        if (draw_count >= sizeof draws / sizeof draws[0]) abort();
        Draw *draw = &draws[draw_count++];
        draw->digits = 1;
        snprintf(draw->text, sizeof draw->text, "%s", (const char *)recomp_memory(*recomp_memory_u32(argument), 1u));
        draw->x = (int16_t)*recomp_memory_u16(ORIGIN);
        draw->y = (int16_t)*recomp_memory_u16(ORIGIN + 2u);
        memcpy(&draw->scale, recomp_memory(ORIGIN + 0x10u, 4u), 4u);
        draw->mode = *recomp_memory(SPRITE_MODE, 1u);
        recomp_runtime.registers.eax = 1u;
        return;
    }
    if (guest_address == UI_TEXT_MEASURE) {
        const uint32_t state = *recomp_memory_u32(argument);
        const uint32_t text = *recomp_memory_u32(state + 0x04u);
        uint32_t bits = *recomp_memory_u32(argument + 4u);
        float scale;
        memcpy(&scale, &bits, sizeof scale);
        unsigned chars = 0u;
        for (;;) {
            uint16_t value;
            memcpy(&value, recomp_memory(text + 2u * chars, 2u), 2u);
            if (value == 0u) break;
            ++chars;
        }
        recomp_runtime.fpu_stack[recomp_runtime.fpu_top] = 6.0f * (float)chars * scale;
        recomp_runtime.registers.eax = 0u;
        return;
    }
    fprintf(stderr, "unexpected guest call %08x\n", guest_address);
    abort();
}

static void begin(void)
{
    memset(stack, 0, sizeof stack);
    memset(runner, 0, sizeof runner);
    memset(data, 0, sizeof data);
    memset(draws, 0, sizeof draws);
    draw_count = 0u;
    resets = 0u;
    recomp_runtime.registers.esp = STACK + sizeof stack - 0x100u;
    recomp_runtime.registers.eax = 0u;
    recomp_runtime.fpu_top = 0u;
    /* The game's charset-0 line height: 12 px at scale 1. */
    const uint16_t line = 12u;
    memcpy(recomp_memory(FONT_LINE, 2u), &line, 2u);
    recomp_game_hud_text_install();
}

int main(void)
{
    RecompHudTextStyle style;

    begin();
    recomp_hud_text_style(&style);
    expect("default label colour", style.label == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("default value colour", style.value == RECOMP_HUD_TEXT_ARGB_VALUE);
    expect("default positive colour", style.positive == RECOMP_HUD_TEXT_ARGB_POSITIVE);
    expect("default negative colour", style.negative == RECOMP_HUD_TEXT_ARGB_NEGATIVE);
    expect("default scale", style.scale > 0.89f && style.scale < 0.91f);
    expect("default layer", style.layer == RECOMP_HUD_TEXT_LAYER);
    expect("default numerals", style.numerals);
    expect("font ready", recomp_hud_text_ready());

    /* One run at 640x480 x 16, y 20 becomes x 288 and y 320 in the game's
       1/16-px 720x480 layer, lavender at scale 0.9, layer 3, left/top. */
    expect("draw", recomp_hud_text_draw("AB", 16, 20, RECOMP_HUD_TEXT_LABEL, &style));
    expect("one run", draw_count == 1u);
    expect("run is lettering", !draws[0].digits);
    expect("run text", strcmp(draws[0].text, "AB") == 0);
    expect("run x", draws[0].x == 288);
    expect("run y", draws[0].y == 320);
    expect("run colour", draws[0].colour == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("run scale", draws[0].scale > 0.89f && draws[0].scale < 0.91f);
    expect("run style", (draws[0].flags >> 24 & 0xfu) == 0u);
    expect("run layer", (draws[0].flags >> 16 & 0xffu) == 3u);
    expect("run language", (draws[0].flags >> 8 & 0xfu) == 1u);
    expect("run kerning", (draws[0].flags & 0x1000u) != 0u);
    expect("run uniform", (draws[0].flags & 0x8000u) != 0u);
    expect("run enabled", (draws[0].flags & 0x10000000u) != 0u);
    expect("run align", (draws[0].flags & 0xffu) == 0u);
    expect("one reset per run", resets == 1u);

    /* Tones pick the game's accents; a style colour of 0 keeps the game's.
       Coloured runs are lettering even when they are numbers, as the Sparring
       menu's stat values are. */
    expect("negative", recomp_hud_text_draw("-7", 0, 0, RECOMP_HUD_TEXT_NEGATIVE, &style));
    expect("negative is lettering", !draws[1].digits && draws[1].colour == RECOMP_HUD_TEXT_ARGB_NEGATIVE);
    style.positive = 0x11223344u;
    expect("custom positive", recomp_hud_text_draw("+3", 0, 0, RECOMP_HUD_TEXT_POSITIVE, &style));
    expect("custom positive colour", !draws[2].digits && draws[2].colour == 0x11223344u);
    style.positive = RECOMP_HUD_TEXT_ARGB_POSITIVE;

    /* Alignment and anchors ride in flags byte 0, as the engine reads them. */
    style.align = RECOMP_HUD_TEXT_RIGHT;
    style.valign = RECOMP_HUD_TEXT_RIGHT;
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    style.anchor_y = RECOMP_HUD_TEXT_ANCHOR_MIDDLE;
    expect("aligned", recomp_hud_text_draw("X", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    expect("align byte", (draws[3].flags & 0xffu) ==
        (RECOMP_HUD_TEXT_RIGHT | RECOMP_HUD_TEXT_RIGHT << 2 | RECOMP_HUD_TEXT_ANCHOR_RIGHT << 4 |
         RECOMP_HUD_TEXT_ANCHOR_MIDDLE << 6));
    expect("value colour", draws[3].colour == RECOMP_HUD_TEXT_ARGB_VALUE);

    /* A plain number VALUE is the game's score digits: left from the origin
       at 1/16 px, scale in the draw state, sprite mode 2, the info bar's
       digit rise above the label row. Width is int(14 * 0.9) = 12 per digit. */
    recomp_hud_text_style(&style);
    const unsigned before = draw_count;
    expect("digits", recomp_hud_text_draw("40", 100, 50, RECOMP_HUD_TEXT_VALUE, &style));
    Draw *number = &draws[before];
    expect("digits are the score digits", number->digits && strcmp(number->text, "40") == 0);
    expect("digits x", number->x == 100 * 18);
    expect("digits y", number->y == 50 * 16 - 88);
    expect("digits scale", number->scale > 0.89f && number->scale < 0.91f);
    expect("digits mode", number->mode == 2u);
    style.align = RECOMP_HUD_TEXT_RIGHT;
    expect("digits right", recomp_hud_text_draw("40", 100, 50, RECOMP_HUD_TEXT_VALUE, &style));
    expect("digits right x", draws[before + 1].x == 100 * 18 - 24 * 16);
    style.align = RECOMP_HUD_TEXT_CENTRE;
    expect("digits centre", recomp_hud_text_draw("40", 100, 50, RECOMP_HUD_TEXT_VALUE, &style));
    expect("digits centre x", draws[before + 2].x == 100 * 18 - 24 * 8);
    recomp_hud_text_style(&style);
    expect("percent digits", recomp_hud_text_draw("100%", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        draws[before + 3].digits);

    /* Other characters, numerals off, and labels are the lettering. */
    expect("letters in a value", recomp_hud_text_draw("12f", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[before + 4].digits);
    style.numerals = false;
    expect("numerals off", recomp_hud_text_draw("40", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[before + 5].digits);
    recomp_hud_text_style(&style);
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    expect("anchored digits", recomp_hud_text_draw("40", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[before + 6].digits);
    recomp_hud_text_style(&style);
    expect("digit label", recomp_hud_text_draw("40", 0, 0, RECOMP_HUD_TEXT_LABEL, &style) &&
        !draws[before + 7].digits);

    /* A run leaves the page's draw state and the guest stack as it found them. */
    const uint32_t esp = recomp_runtime.registers.esp;
    const uint16_t origin = 0x1234u;
    memcpy(recomp_memory(ORIGIN, 2u), &origin, 2u);
    *recomp_memory(SPRITE_MODE, 1u) = 7u;
    expect("digits again", recomp_hud_text_draw("1", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    expect("lettering again", recomp_hud_text_draw("A", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("origin kept", *recomp_memory_u16(ORIGIN) == 0x1234u);
    expect("mode kept", *recomp_memory(SPRITE_MODE, 1u) == 7u);
    expect("stack kept", recomp_runtime.registers.esp == esp);

    /* A row is the info bar's layout: label at x, value ending at x + width. */
    const unsigned rows = draw_count;
    expect("row", recomp_hud_text_row("FRAME", "+3", 10, 30, 100, RECOMP_HUD_TEXT_POSITIVE, &style));
    expect("row runs", draw_count == rows + 2u);
    expect("row label", strcmp(draws[rows].text, "FRAME") == 0 && draws[rows].x == 180 &&
        (draws[rows].flags & 0x3u) == RECOMP_HUD_TEXT_LEFT && draws[rows].colour == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("row value", strcmp(draws[rows + 1].text, "+3") == 0 && draws[rows + 1].x == (10 + 100) * 18 &&
        (draws[rows + 1].flags & 0x3u) == RECOMP_HUD_TEXT_RIGHT &&
        draws[rows + 1].colour == RECOMP_HUD_TEXT_ARGB_POSITIVE);

    /* Width and height use the game's own metrics, converted to 640x480. */
    expect("width scale 1", recomp_hud_text_width("ABC", RECOMP_HUD_TEXT_LABEL, &(RecompHudTextStyle){.scale = 1.0f}) == 16);
    expect("width default", recomp_hud_text_width("ABC", RECOMP_HUD_TEXT_LABEL, NULL) == 14);
    expect("width digits", recomp_hud_text_width("40", RECOMP_HUD_TEXT_VALUE, NULL) == 21);
    expect("width coloured digits", recomp_hud_text_width("40", RECOMP_HUD_TEXT_POSITIVE, NULL) == 10);
    expect("width spaced digits", recomp_hud_text_width("  4", RECOMP_HUD_TEXT_VALUE, NULL) == 32);
    expect("height scale 1", recomp_hud_text_height(1.0f) == 11);
    expect("height default", recomp_hud_text_height(0.0f) == 10);

    /* Printable ASCII, newlines and spaces survive; other bytes read as '?'. */
    const unsigned text_rows = draw_count;
    expect("newline", recomp_hud_text_draw("A\nB\tC", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("newline text", strcmp(draws[text_rows].text, "A\nB?C") == 0);
    expect("empty", !recomp_hud_text_draw("", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("null", !recomp_hud_text_draw(NULL, 0, 0, RECOMP_HUD_TEXT_LABEL, &style));

    static char long_text[256];
    memset(long_text, 'A', sizeof long_text - 1u);
    expect("long draw", recomp_hud_text_draw(long_text, 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("long truncates", strlen(draws[text_rows + 1].text) == RECOMP_HUD_TEXT_CHARS - 1u);
    memset(long_text, '7', sizeof long_text - 1u);
    expect("long number is lettering", recomp_hud_text_draw(long_text, 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[text_rows + 2].digits);

    /* Before the game's font metrics load, nothing is drawn or measured. */
    memset(recomp_memory(FONT_LINE, 2u), 0, 2u);
    expect("font not ready", !recomp_hud_text_ready());
    expect("draw before font", !recomp_hud_text_draw("A", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("digits before font", !recomp_hud_text_draw("4", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    expect("width before font", recomp_hud_text_width("A", RECOMP_HUD_TEXT_LABEL, NULL) == -1);
    expect("height before font", recomp_hud_text_height(1.0f) == -1);

    if (failures == 0) puts("game hud text tests passed");
    return failures != 0;
}
