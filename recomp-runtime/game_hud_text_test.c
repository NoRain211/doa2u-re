/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_hud_text.h"
#include "d3d8_adapter.h"
#include "runtime.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The HUD text module's layout, colour, measurement and hook contract, against
   a synthetic guest: the game's text engine (0xb20b0), score digits (0xbb370),
   state reset (0x6baa0), width measure (0xaef60) and list flush (0xb0600) are
   replaced by recorders that, like the real ones, scribble text-dependent
   bytes below ESP and queue entries into the 2D list. */

enum {
    STACK = 0x00100000u,
    RUNNER = 0x03f00000u,
    RUNNER_SIZE = 0x00010000u,
    INIT = 0x0068e000u,
    INIT_SIZE = 0x00005000u,
    DATA = 0x0087c000u,
    DATA_SIZE = 0x00050000u,
    INIT_PENDING = 0x0068ebd4u,
    BATTLE = 0x0087cfa0u,
    UI_TEXT_DRAW = 0x000b20b0u,
    UI_TEXT_MEASURE = 0x000aef60u,
    UI_STATE_RESET = 0x0006baa0u,
    UI_LIST_DRAW = 0x000b0600u,
    UI_SPRITE_DRAW = 0x000b1060u,
    SCORE_DIGITS = 0x000bb370u,
    DIGIT_STATE = 0x00692250u,
    FONT_LINE = 0x0088eec0u,
    QUEUE_FIRST = 0x0088eed8u,
    QUEUE_TAIL = 0x008a0754u,
    CLIP_COUNT = 0x008a0758u,
    NODE_ALLOC = 0x008a0178u,
    TEXT_VARS = 0x008a0188u,
    LAYER_TAIL = 0x008a0940u,
    ORIGIN = 0x008a0980u,
    SPRITE_SCALE_X = 0x008a0990u,
    SPRITE_MODE = 0x008a0998u,
    FLUSH_WRITE = 0x008a0e60u,
    NEWLINE_SCRATCH = 0x008a0e9cu,
    ENTRY_BYTES = 0x30u,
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
static uint8_t init[INIT_SIZE];
static uint8_t data[DATA_SIZE];

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= STACK && address + width <= STACK + sizeof stack) return stack + (address - STACK);
    if (address >= RUNNER && address + width <= RUNNER + sizeof runner) return runner + (address - RUNNER);
    if (address >= INIT && address + width <= INIT + sizeof init) return init + (address - INIT);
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

/* The runtime's x87 and SSE context, as runtime.c saves it. */
void recomp_fpu_context_save(RecompFpuContext *context)
{
    memcpy(context->mmx, recomp_runtime.mmx, sizeof context->mmx);
    context->fpu_status_cc = recomp_runtime.fpu_status_cc;
    context->direction_flag = recomp_runtime.direction_flag;
    context->arithmetic_flags = recomp_runtime.arithmetic_flags;
    memcpy(context->xmm, recomp_runtime.xmm, sizeof context->xmm);
    memcpy(context->fpu_stack, recomp_runtime.fpu_stack, sizeof context->fpu_stack);
    context->fpu_top = recomp_runtime.fpu_top;
    context->fpu_control_word = recomp_runtime.fpu_control_word;
    context->fpu_compare = recomp_runtime.fpu_compare;
}
void recomp_fpu_context_restore(const RecompFpuContext *context)
{
    memcpy(recomp_runtime.mmx, context->mmx, sizeof recomp_runtime.mmx);
    recomp_runtime.fpu_status_cc = context->fpu_status_cc;
    recomp_runtime.direction_flag = context->direction_flag;
    recomp_runtime.arithmetic_flags = context->arithmetic_flags;
    memcpy(recomp_runtime.xmm, context->xmm, sizeof recomp_runtime.xmm);
    memcpy(recomp_runtime.fpu_stack, context->fpu_stack, sizeof recomp_runtime.fpu_stack);
    recomp_runtime.fpu_top = context->fpu_top;
    recomp_runtime.fpu_control_word = context->fpu_control_word;
    recomp_runtime.fpu_compare = context->fpu_compare;
}

static uint32_t swaps;
uint32_t recomp_d3d8_swap_counter(void) { return swaps; }
static bool skip_hidden_draw;
bool recomp_live_skip_hidden_draw(void) { return skip_hidden_draw; }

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
static unsigned resets, flushes;
static uint32_t flush_tail, measure_flags;
static unsigned measure_calls;
static uint32_t tail_at_start;
static struct {
    unsigned calls;
    uint16_t type, mode;
    uint32_t id, flags, colour, result;
    int x, y;
    float scale_x, scale_y;
} sprite;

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

/* What the engine does to guest RAM besides drawing: a queue entry at the
   tail, the node allocator and text variables, a layer tail, the newline
   scratch and text-dependent frames far below ESP. */
static void engine_writes(unsigned seed)
{
    const uint32_t tail = *recomp_memory_u32(QUEUE_TAIL);
    if (tail != 0u) {
        memset(recomp_memory(tail, ENTRY_BYTES), (int)(0x40u + seed), ENTRY_BYTES);
        *recomp_memory_u32(QUEUE_TAIL) = tail + ENTRY_BYTES;
    }
    *recomp_memory_u32(NODE_ALLOC) += 8u;
    *recomp_memory_u32(TEXT_VARS) = 0x1000u + seed;
    *recomp_memory_u32(LAYER_TAIL) += 8u;
    *recomp_memory_u32(NEWLINE_SCRATCH) = seed;
    const uint32_t esp = recomp_runtime.registers.esp;
    *recomp_memory_u32(esp - 0x300u) = 0xdead0000u + seed;
    *recomp_memory_u32(esp - 0x600u) = 0xbeef0000u + seed;
}

void recomp_dispatch_indirect_site(uint32_t guest_address, uint32_t saved_esp, const char *site, int line)
{
    (void)site;
    (void)line;
    (void)saved_esp;
    const uint32_t argument = recomp_runtime.registers.esp + 4u;
    if (guest_address == UI_STATE_RESET) {
        ++resets;
        /* The real reset zeroes the origin, mode and clip depth; the module must put its own back. */
        memset(recomp_memory(ORIGIN, 0x24u), 0, 0x24u);
        *recomp_memory_u32(CLIP_COUNT) = 0u;
        recomp_runtime.registers.eax = 0u;
        recomp_runtime.registers.ecx = 0x77u;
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
        engine_writes((unsigned)(unsigned char)draw->text[0]);
        recomp_runtime.registers.eax = 1u;
        return;
    }
    if (guest_address == UI_SPRITE_DRAW) {
        const uint32_t descriptor = *recomp_memory_u32(argument);
        ++sprite.calls;
        sprite.type = *recomp_memory_u16(descriptor);
        sprite.mode = *recomp_memory_u16(descriptor + 0x02u);
        sprite.id = *recomp_memory_u32(descriptor + 0x04u);
        sprite.x = (int16_t)*recomp_memory_u16(descriptor + 0x0cu);
        sprite.y = (int16_t)*recomp_memory_u16(descriptor + 0x0eu);
        sprite.flags = *recomp_memory_u32(descriptor + 0x10u);
        memcpy(&sprite.scale_x, recomp_memory(descriptor + 0x14u, 4u), 4u);
        memcpy(&sprite.scale_y, recomp_memory(descriptor + 0x18u, 4u), 4u);
        sprite.colour = *recomp_memory_u32(descriptor + 0x1cu);
        engine_writes(1u);
        recomp_runtime.registers.eax = sprite.result;
        return;
    }
    if (guest_address == SCORE_DIGITS) {
        if (draw_count >= sizeof draws / sizeof draws[0]) abort();
        Draw *draw = &draws[draw_count++];
        draw->digits = 1;
        snprintf(draw->text, sizeof draw->text, "%s", (const char *)recomp_memory(*recomp_memory_u32(argument), 1u));
        draw->x = (int16_t)*recomp_memory_u16(ORIGIN);
        draw->y = (int16_t)*recomp_memory_u16(ORIGIN + 2u);
        memcpy(&draw->scale, recomp_memory(SPRITE_SCALE_X, 4u), 4u);
        draw->mode = *recomp_memory(SPRITE_MODE, 1u);
        *recomp_memory_u32(DIGIT_STATE) = *recomp_memory_u32(argument); /* draw_score_digits keeps its text pointer */
        engine_writes((unsigned)(unsigned char)draw->text[0]);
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
        ++measure_calls;
        measure_flags = *recomp_memory(state + 0x09u, 1u) | (uint32_t)*recomp_memory(state + 0x0au, 1u) << 8 |
            (uint32_t)*recomp_memory(state + 0x0bu, 1u) << 16;
        engine_writes(chars);
        /* The result is a push onto the x87 stack. */
        recomp_runtime.fpu_top = (recomp_runtime.fpu_top - 1u) & 7u;
        recomp_runtime.fpu_stack[recomp_runtime.fpu_top] = 6.0f * (float)chars * scale;
        recomp_runtime.registers.eax = 0u;
        return;
    }
    fprintf(stderr, "unexpected guest call %08x\n", guest_address);
    abort();
}

/* The game's flush reads the queue and writes state of its own. */
void sub_000B0600(void)
{
    ++flushes;
    flush_tail = *recomp_memory_u32(QUEUE_TAIL);
    *recomp_memory_u32(FLUSH_WRITE) = 0x1000u + flushes;
}

static void clear_guest(void)
{
    memset(stack, 0, sizeof stack);
    memset(runner, 0, sizeof runner);
    memset(init, 0, sizeof init);
    memset(data, 0, sizeof data);
    memset(draws, 0, sizeof draws);
    draw_count = 0u;
    memset(&sprite, 0, sizeof sprite);
    sprite.result = 1u;
    resets = 0u;
    flushes = 0u;
    flush_tail = 0u;
    measure_calls = 0u;
    recomp_runtime.registers.esp = STACK + sizeof stack - 0x100u;
    recomp_runtime.registers.eax = 0u;
    recomp_runtime.fpu_top = 0u;
    /* The game's charset-0 line height: 12 px at scale 1, once its UI has initialised. */
    const uint16_t line = 12u;
    memcpy(recomp_memory(FONT_LINE, 2u), &line, 2u);
    *recomp_memory_u32(INIT_PENDING) = 0u;
    /* An open 2D list: entries from the first slot, nodes after the heads. */
    tail_at_start = QUEUE_FIRST + 0x120u;
    *recomp_memory_u32(QUEUE_TAIL) = tail_at_start;
    *recomp_memory_u32(NODE_ALLOC) = 0x0089c178u;
    *recomp_memory_u32(LAYER_TAIL) = 0x0089c130u;
}

static void set_demo(const char *value)
{
#ifdef _WIN32
    _putenv_s("RECOMP_GAME_HUD_TEXT_DEMO", value != NULL ? value : "");
#else
    if (value != NULL) setenv("RECOMP_GAME_HUD_TEXT_DEMO", value, 1);
    else unsetenv("RECOMP_GAME_HUD_TEXT_DEMO");
#endif
}

static void begin(const char *demo)
{
    clear_guest();
    set_demo(demo);
    recomp_game_hud_text_install();
}

static RecompFunction hook(void)
{
    return recomp_game_hud_text_lookup_manual(UI_LIST_DRAW);
}

/* One presented frame: the hook with a fresh swap counter. */
static void present(void)
{
    ++swaps;
    hook()();
}

/* ---- Scenarios run inside the draw callback ------------------------------ */

static void (*scenario)(void);
static void scenario_draw(void) { if (scenario != NULL) scenario(); }

static RecompHudTextStyle style;
static const char *host_text = "A";

static void layout(void)
{
    recomp_hud_text_style(&style);

    /* One run at 640x480 x 16, y 20 becomes x 288 and y 320 in the game's
       1/16-px 720x480 layer, lavender at scale 0.9, layer 3, left/top: the
       flags Sparring's labels use. */
    expect("draw", recomp_hud_text_draw("AB", 16, 20, RECOMP_HUD_TEXT_LABEL, &style));
    expect("one run", draw_count == 1u);
    expect("run is lettering", !draws[0].digits);
    expect("run text", strcmp(draws[0].text, "AB") == 0);
    expect("run x", draws[0].x == 288);
    expect("run y", draws[0].y == 320);
    expect("run colour", draws[0].colour == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("run scale", draws[0].scale > 0.89f && draws[0].scale < 0.91f);
    expect("run flags are Sparring's", draws[0].flags == 0x30031100u);
    expect("one reset per run", resets == 1u);

    /* Tones pick the game's accents; a style colour of 0 keeps the game's.
       The face is the caller's: a coloured number is lettering. */
    expect("negative", recomp_hud_text_draw("-7", 0, 0, RECOMP_HUD_TEXT_NEGATIVE, &style));
    expect("negative is lettering", !draws[1].digits && draws[1].colour == RECOMP_HUD_TEXT_ARGB_NEGATIVE);
    style.positive = 0x11223344u;
    expect("custom positive", recomp_hud_text_draw("+3", 0, 0, RECOMP_HUD_TEXT_POSITIVE, &style));
    expect("custom positive colour", !draws[2].digits && draws[2].colour == 0x11223344u);
    style.positive = 0u;
    expect("zero keeps the game's", recomp_hud_text_draw("+3", 0, 0, RECOMP_HUD_TEXT_POSITIVE, &style) &&
        draws[3].colour == RECOMP_HUD_TEXT_ARGB_POSITIVE);
    style.positive = RECOMP_HUD_TEXT_ARGB_POSITIVE;

    /* Alignment and anchors ride in flags byte 0, as the engine reads them:
       Sparring's right-aligned label has byte 0x02. */
    style.align = RECOMP_HUD_TEXT_RIGHT;
    expect("right aligned", recomp_hud_text_draw("X", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("right is Sparring's 0x30031102", draws[4].flags == 0x30031102u);
    style.valign = RECOMP_HUD_TEXT_BOTTOM;
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    style.anchor_y = RECOMP_HUD_TEXT_ANCHOR_MIDDLE;
    expect("aligned", recomp_hud_text_draw("X", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    expect("align byte", (draws[5].flags & 0xffu) ==
        (RECOMP_HUD_TEXT_RIGHT | RECOMP_HUD_TEXT_BOTTOM << 2 | RECOMP_HUD_TEXT_ANCHOR_RIGHT << 4 |
         RECOMP_HUD_TEXT_ANCHOR_MIDDLE << 6));
    expect("value colour", draws[5].colour == RECOMP_HUD_TEXT_ARGB_VALUE);

    /* A DIGITS value is the game's score digits: left from the origin at
       1/16 px, scale in the draw state, sprite mode 2, the info bar's digit
       rise above the label row. Width is int(14 * 0.9) = 12 per digit. */
    recomp_hud_text_style(&style);
    style.face = RECOMP_HUD_TEXT_DIGITS;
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
    style.align = RECOMP_HUD_TEXT_LEFT;
    expect("percent digits", recomp_hud_text_draw("100%", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        draws[before + 3].digits);
    expect("digits ignore the tone", recomp_hud_text_draw("1", 0, 0, RECOMP_HUD_TEXT_NEGATIVE, &style) &&
        draws[before + 4].digits);

    /* The face is the caller's, not the content's: a number in LETTERS is
       lettering, a word in DIGITS or an anchored digit run is refused. */
    style.face = RECOMP_HUD_TEXT_LETTERS;
    const unsigned faces = draw_count;
    expect("number as letters", recomp_hud_text_draw("62", 0, 0, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[faces].digits);
    style.face = RECOMP_HUD_TEXT_DIGITS;
    expect("unit in digits refused", !recomp_hud_text_draw("62ms", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    expect("refusal draws nothing", draw_count == faces + 1u);
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    expect("anchored digits refused", !recomp_hud_text_draw("40", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    recomp_hud_text_style(&style);
    style.face = RECOMP_HUD_TEXT_DIGITS;
    expect("digit label is lettering in a row", recomp_hud_text_row("40", "7", 0, 0, 50, RECOMP_HUD_TEXT_VALUE, &style) &&
        !draws[faces + 1].digits && draws[faces + 2].digits);
    recomp_hud_text_style(&style);

    /* The text the engine sees: no '@' escapes (flags bit 29), UTF-8 and
       controls as one '?', a newline kept. */
    const unsigned text_rows = draw_count;
    expect("escape text", recomp_hud_text_draw("@w1 ]", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("escape text kept", strcmp(draws[text_rows].text, "@w1 ]") == 0 && (draws[text_rows].flags & 0x20000000u));
    expect("newline", recomp_hud_text_draw("A\nB\tC", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("newline text", strcmp(draws[text_rows + 1].text, "A\nB?C") == 0);
    expect("utf-8", recomp_hud_text_draw("caf\xc3\xa9 \xe2\x82\xac!", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("utf-8 text", strcmp(draws[text_rows + 2].text, "caf? ?!") == 0);
    expect("empty", !recomp_hud_text_draw("", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("null", !recomp_hud_text_draw(NULL, 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    static char long_text[256];
    memset(long_text, 'A', sizeof long_text - 1u);
    expect("long draw", recomp_hud_text_draw(long_text, 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("long truncates", strlen(draws[text_rows + 3].text) == RECOMP_HUD_TEXT_CHARS - 1u);
    memset(long_text, '7', sizeof long_text - 1u);
    style.face = RECOMP_HUD_TEXT_DIGITS;
    expect("long number refused", !recomp_hud_text_draw(long_text, 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    recomp_hud_text_style(&style);

    /* A run leaves the page's draw state, the registers and the stack as it found them. */
    const uint32_t esp = recomp_runtime.registers.esp;
    const uint16_t origin = 0x1234u;
    memcpy(recomp_memory(ORIGIN, 2u), &origin, 2u);
    *recomp_memory(SPRITE_MODE, 1u) = 7u;
    *recomp_memory_u32(CLIP_COUNT) = 3u;
    *recomp_memory_u32(DIGIT_STATE) = 0x5150u;
    recomp_runtime.registers.eax = 0xcafe0001u;
    recomp_runtime.registers.ecx = 0xcafe0002u;
    style.face = RECOMP_HUD_TEXT_DIGITS;
    expect("digits again", recomp_hud_text_draw("1", 0, 0, RECOMP_HUD_TEXT_VALUE, &style));
    style.face = RECOMP_HUD_TEXT_LETTERS;
    expect("lettering again", recomp_hud_text_draw("A", 0, 0, RECOMP_HUD_TEXT_LABEL, &style));
    expect("origin kept", *recomp_memory_u16(ORIGIN) == 0x1234u);
    expect("mode kept", *recomp_memory(SPRITE_MODE, 1u) == 7u);
    expect("clip depth kept", *recomp_memory_u32(CLIP_COUNT) == 3u);
    expect("score digit state kept", *recomp_memory_u32(DIGIT_STATE) == 0x5150u);
    expect("stack kept", recomp_runtime.registers.esp == esp);
    expect("eax kept", recomp_runtime.registers.eax == 0xcafe0001u);
    expect("ecx kept", recomp_runtime.registers.ecx == 0xcafe0002u);

    /* A sprite: the pause menu's descriptor at 1/16 px, the layer in the flags'
       low byte, and the same page state, registers and stack kept. */
    const unsigned resets_before = resets;
    expect("sprite", recomp_hud_sprite_draw(0x1234u, 16, 20) && sprite.calls == 1u);
    expect("sprite descriptor", sprite.type == 0x20u && sprite.mode == 0x101u && sprite.id == 0x1234u);
    expect("sprite position", sprite.x == 288 && sprite.y == 320);
    expect("sprite flags", sprite.flags == (0x10000000u | RECOMP_HUD_TEXT_LAYER));
    expect("sprite scale and colour", sprite.scale_x == 1.0f && sprite.scale_y == 1.0f && sprite.colour == 0xffffffffu);
    expect("sprite resets the state once", resets == resets_before + 1u);
    expect("sprite off the 1/16 px range", !recomp_hud_sprite_draw(1u, 4000, 0) && sprite.calls == 1u);
    expect("sprite 32-bit multiply overflow rejected",
        !recomp_hud_sprite_draw(1u, 0, 0x10000000) && !recomp_hud_sprite_draw(1u, INT_MAX, INT_MIN) &&
        sprite.calls == 1u);
    expect("sprite origin kept", *recomp_memory_u16(ORIGIN) == 0x1234u);
    expect("sprite mode kept", *recomp_memory(SPRITE_MODE, 1u) == 7u);
    expect("sprite clip depth kept", *recomp_memory_u32(CLIP_COUNT) == 3u);
    expect("sprite stack kept", recomp_runtime.registers.esp == esp);
    expect("sprite eax kept", recomp_runtime.registers.eax == 0xcafe0001u);
    expect("sprite ecx kept", recomp_runtime.registers.ecx == 0xcafe0002u);
    sprite.result = 0u;
    expect("sprite reports a full queue", !recomp_hud_sprite_draw(0x1234u, 16, 20) && sprite.calls == 2u);
    expect("sprite full queue keeps eax", recomp_runtime.registers.eax == 0xcafe0001u);
    sprite.result = 1u;
    *recomp_memory_u32(INIT_PENDING) = 1u;
    expect("no sprite before the UI initialises", !recomp_hud_sprite_draw(1u, 0, 0) && sprite.calls == 2u);
    *recomp_memory_u32(INIT_PENDING) = 0u;
    memset(recomp_memory(FONT_LINE, 2u), 0, 2u);
    expect("no sprite before the font", !recomp_hud_sprite_draw(1u, 0, 0) && sprite.calls == 2u);
    memcpy(recomp_memory(FONT_LINE, 2u), &(const uint16_t){12u}, 2u);
}

static void rows(void)
{
    recomp_hud_text_style(&style);
    unsigned at = draw_count;

    /* Left anchor, left align: label at x, value ending at x + width. */
    expect("row", recomp_hud_text_row("FRAME", "+3", 10, 30, 100, RECOMP_HUD_TEXT_POSITIVE, &style));
    expect("row runs", draw_count == at + 2u);
    expect("row label", strcmp(draws[at].text, "FRAME") == 0 && draws[at].x == 10 * 18 &&
        (draws[at].flags & 0x3u) == RECOMP_HUD_TEXT_LEFT && draws[at].colour == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("row value", strcmp(draws[at + 1].text, "+3") == 0 && draws[at + 1].x == (10 + 100) * 18 &&
        (draws[at + 1].flags & 0x3u) == RECOMP_HUD_TEXT_RIGHT &&
        draws[at + 1].colour == RECOMP_HUD_TEXT_ARGB_POSITIVE);
    expect("row same y", draws[at].y == 30 * 16 && draws[at + 1].y == 30 * 16);

    /* align says where x sits on the row. */
    at = draw_count;
    style.align = RECOMP_HUD_TEXT_RIGHT;
    expect("row right", recomp_hud_text_row("FRAME", "+3", 110, 30, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("row right label", draws[at].x == 10 * 18 && (draws[at].flags & 0x3u) == RECOMP_HUD_TEXT_LEFT);
    expect("row right value", draws[at + 1].x == 110 * 18 && (draws[at + 1].flags & 0x3u) == RECOMP_HUD_TEXT_RIGHT);
    at = draw_count;
    style.align = RECOMP_HUD_TEXT_CENTRE;
    expect("row centre", recomp_hud_text_row("FRAME", "+3", 60, 30, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("row centre label", draws[at].x == 10 * 18);
    expect("row centre value", draws[at + 1].x == 110 * 18);

    /* A right anchor's x is a distance from the right edge growing inward: a
       row ending at distance 20 puts its value at 20 and its label 100 further in. */
    recomp_hud_text_style(&style);
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    style.align = RECOMP_HUD_TEXT_RIGHT;
    at = draw_count;
    expect("row right anchor", recomp_hud_text_row("FRAME", "+3", 20, 30, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("right anchor label", draws[at].x == 120 * 18 && (draws[at].flags & 0xf3u) == (0x20u | RECOMP_HUD_TEXT_LEFT));
    expect("right anchor value", draws[at + 1].x == 20 * 18 && (draws[at + 1].flags & 0xf3u) == (0x20u | RECOMP_HUD_TEXT_RIGHT));
    /* With the default left align the row extends toward the edge from x. */
    style.align = RECOMP_HUD_TEXT_LEFT;
    at = draw_count;
    expect("row right anchor left", recomp_hud_text_row("FRAME", "+3", 120, 30, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("right anchor left label", draws[at].x == 120 * 18);
    expect("right anchor left value", draws[at + 1].x == 20 * 18);

    /* A bottom anchor keeps the y the caller gave and sets the anchor bits. */
    recomp_hud_text_style(&style);
    style.anchor_y = RECOMP_HUD_TEXT_ANCHOR_BOTTOM;
    style.valign = RECOMP_HUD_TEXT_BOTTOM;
    at = draw_count;
    expect("row bottom", recomp_hud_text_row("FRAME", "+3", 10, 4, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("bottom y", draws[at].y == 4 * 16 && draws[at + 1].y == 4 * 16);
    expect("bottom bits", (draws[at].flags & 0xccu) == (RECOMP_HUD_TEXT_ANCHOR_BOTTOM << 6 | RECOMP_HUD_TEXT_BOTTOM << 2) &&
        (draws[at + 1].flags & 0xccu) == (RECOMP_HUD_TEXT_ANCHOR_BOTTOM << 6 | RECOMP_HUD_TEXT_BOTTOM << 2));

    /* A centre anchor grows from the frame's centre in the same direction. */
    recomp_hud_text_style(&style);
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_CENTRE;
    at = draw_count;
    expect("row centre anchor", recomp_hud_text_row("FRAME", "+3", -50, 30, 100, RECOMP_HUD_TEXT_VALUE, &style));
    expect("centre anchor", draws[at].x == -50 * 18 && draws[at + 1].x == 50 * 18);

    /* An empty part is left out; the other still draws. */
    recomp_hud_text_style(&style);
    at = draw_count;
    expect("row without value", recomp_hud_text_row("FRAME", "", 10, 30, 100, RECOMP_HUD_TEXT_VALUE, &style) &&
        draw_count == at + 1u && strcmp(draws[at].text, "FRAME") == 0);
    expect("row without label", recomp_hud_text_row("", "+3", 10, 30, 100, RECOMP_HUD_TEXT_VALUE, &style) &&
        draw_count == at + 2u && strcmp(draws[at + 1].text, "+3") == 0 && draws[at + 1].x == 110 * 18);
    expect("row null label", recomp_hud_text_row(NULL, "+3", 10, 30, 100, RECOMP_HUD_TEXT_VALUE, &style) &&
        draw_count == at + 3u);
    expect("row empty", !recomp_hud_text_row("", NULL, 10, 30, 100, RECOMP_HUD_TEXT_VALUE, &style) &&
        draw_count == at + 3u);
    expect("row a part fails", !recomp_hud_text_row("A", "x", 10, 30, 100, RECOMP_HUD_TEXT_VALUE,
        &(RecompHudTextStyle){.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT, .face = RECOMP_HUD_TEXT_DIGITS}));
}

static void measure(void)
{
    /* Width and height use the game's own metrics, converted to 640x480. */
    expect("width scale 1", recomp_hud_text_width("ABC", RECOMP_HUD_TEXT_LABEL, &(RecompHudTextStyle){.scale = 1.0f}) == 16);
    expect("width default", recomp_hud_text_width("ABC", RECOMP_HUD_TEXT_LABEL, NULL) == 14);
    expect("width without escapes", measure_flags == (0u | 1u << 8 | 1u << 16));
    expect("width digits", recomp_hud_text_width("40", RECOMP_HUD_TEXT_VALUE,
        &(RecompHudTextStyle){.scale = 0.9f, .face = RECOMP_HUD_TEXT_DIGITS}) == 21);
    expect("width letters in a number", recomp_hud_text_width("40", RECOMP_HUD_TEXT_VALUE, NULL) == 10);
    expect("width spaced digits", recomp_hud_text_width("  4", RECOMP_HUD_TEXT_VALUE,
        &(RecompHudTextStyle){.scale = 0.9f, .face = RECOMP_HUD_TEXT_DIGITS}) == 32);
    expect("width unit in digits", recomp_hud_text_width("62ms", RECOMP_HUD_TEXT_VALUE,
        &(RecompHudTextStyle){.scale = 0.9f, .face = RECOMP_HUD_TEXT_DIGITS}) == -1);
    expect("height scale 1", recomp_hud_text_height(1.0f) == 11);
    expect("height default", recomp_hud_text_height(0.0f) == 10);
}

/* ---- Checks -------------------------------------------------------------- */

#define GUEST_BYTES (sizeof stack + sizeof data)
static void guest_snapshot(uint8_t *out)
{
    memcpy(out, stack, sizeof stack);
    memcpy(out + sizeof stack, data, sizeof data);
}

static int guest_equal(const uint8_t *a, const uint8_t *b, const char *name)
{
    for (size_t i = 0u; i < sizeof stack + sizeof data; ++i)
        if (a[i] != b[i]) {
            fprintf(stderr, "FAIL %s differs at %s+%zx\n", name, i < sizeof stack ? "stack" : "data",
                i < sizeof stack ? i : i - sizeof stack);
            ++failures;
            return 0;
        }
    return 1;
}

/* Text that depends on a host value a rewind does not restore. */
static void host_draw(void)
{
    RecompHudTextStyle s;
    recomp_hud_text_style(&s);
    recomp_hud_text_draw(host_text, 10, 10, RECOMP_HUD_TEXT_LABEL, &s);
    recomp_hud_text_row(host_text, "42", 10, 30, 100, RECOMP_HUD_TEXT_VALUE, &s);
    recomp_hud_text_width(host_text, RECOMP_HUD_TEXT_LABEL, &s);
}

static void hook_checks(void)
{
    begin(NULL);
    expect("lookup", hook() != NULL && recomp_game_hud_text_lookup_manual(0x12345u) == NULL);

    /* With no callback the hook is the flush alone. */
    static uint8_t before[GUEST_BYTES], after_a[GUEST_BYTES], after_b[GUEST_BYTES];
    guest_snapshot(before);
    present();
    expect("passthrough flush", flushes == 1u && draw_count == 0u);
    expect("passthrough writes only the flush", *recomp_memory_u32(FLUSH_WRITE) == 0x1001u);
    *recomp_memory_u32(FLUSH_WRITE) = 0u;
    guest_snapshot(after_a);
    guest_equal(before, after_a, "passthrough");

    /* Callbacks: NULL, duplicates, a full list, removal. */
    expect("add null", !recomp_hud_text_add_draw(NULL));
    expect("add", recomp_hud_text_add_draw(scenario_draw));
    expect("add twice", recomp_hud_text_add_draw(scenario_draw));
    expect("add host", recomp_hud_text_add_draw(host_draw));
    recomp_hud_text_remove_draw(host_draw);
    recomp_hud_text_remove_draw(host_draw);
    expect("add after remove", recomp_hud_text_add_draw(host_draw));

    /* Both callbacks draw once per frame, in the open list, before the flush;
       the list and everything else the engine wrote are back afterwards. */
    clear_guest();
    recomp_game_hud_text_install();
    memset(stack, 0xa5, sizeof stack);
    recomp_runtime.registers.eax = 0x11111111u;
    recomp_runtime.registers.ecx = 0x22222222u;
    recomp_runtime.registers.edx = 0x33333333u;
    recomp_runtime.fpu_top = 3u;
    const uint32_t esp = recomp_runtime.registers.esp;
    guest_snapshot(before);
    host_text = "A";
    scenario = NULL;
    present();
    expect("frame draws", draw_count == 3u && flushes == 1u);
    expect("flush saw the text", flush_tail >= tail_at_start + 2u * ENTRY_BYTES);
    expect("list tail back", *recomp_memory_u32(QUEUE_TAIL) == tail_at_start);
    expect("nodes back", *recomp_memory_u32(NODE_ALLOC) == 0x0089c178u && *recomp_memory_u32(LAYER_TAIL) == 0x0089c130u);
    expect("esp kept", recomp_runtime.registers.esp == esp);
    expect("eax kept", recomp_runtime.registers.eax == 0x11111111u);
    expect("ecx, edx kept", recomp_runtime.registers.ecx == 0x22222222u && recomp_runtime.registers.edx == 0x33333333u);
    expect("x87 top kept", recomp_runtime.fpu_top == 3u);
    expect("flush's own write stays", *recomp_memory_u32(FLUSH_WRITE) == 0x1001u);
    *recomp_memory_u32(FLUSH_WRITE) = 0u;
    guest_snapshot(after_a);
    guest_equal(before, after_a, "frame vs untouched guest");

    /* The same frame again (a rewind's replay keeps the swap counter only if
       the mark was restored; here it was not) draws nothing; a new frame does
       and, with different text, leaves the same guest RAM. */
    const unsigned drawn = draw_count;
    hook()();
    expect("one draw per frame", draw_count == drawn && flushes == 2u);
    *recomp_memory_u32(FLUSH_WRITE) = 0u;
    host_text = "A different, longer text";
    present();
    expect("next frame draws", draw_count > drawn);
    *recomp_memory_u32(FLUSH_WRITE) = 0u;
    guest_snapshot(after_b);
    guest_equal(before, after_b, "frame with other text vs untouched guest");
    guest_equal(after_a, after_b, "frame with other text vs first text");

    /* A rewound frame: the runner area (the mark) goes back and the frame draws again. */
    const uint32_t mark_swaps = swaps;
    memset(runner, 0, sizeof runner);
    recomp_game_hud_text_install();
    const unsigned redraws = draw_count;
    swaps = mark_swaps;
    hook()();
    expect("rewound frame draws again", draw_count > redraws);
    *recomp_memory_u32(FLUSH_WRITE) = 0u;

    /* No open 2D list: the callbacks draw nothing and the flush still runs. */
    *recomp_memory_u32(QUEUE_TAIL) = 0u;
    const unsigned closed = draw_count, flushed = flushes;
    present();
    expect("closed list draws nothing", draw_count == closed && flushes == flushed + 1u);
    *recomp_memory_u32(QUEUE_TAIL) = tail_at_start;

    /* The scenarios, inside a frame. */
    recomp_hud_text_remove_draw(host_draw);
    scenario = layout;
    clear_guest();
    recomp_game_hud_text_install();
    host_text = "";
    present();
    scenario = NULL;
    expect("scenarios ran", draw_count > 10u && flushes == 1u);
    draw_count = 0u;
    scenario = rows;
    present();
    scenario = measure;
    present();
    scenario = NULL;

    /* Outside a callback nothing draws, but measuring works. */
    RecompHudTextStyle outside;
    recomp_hud_text_style(&outside);
    const unsigned outside_draws = draw_count;
    expect("no draw outside", !recomp_hud_text_draw("A", 0, 0, RECOMP_HUD_TEXT_LABEL, &outside) &&
        !recomp_hud_text_row("A", "1", 0, 0, 10, RECOMP_HUD_TEXT_LABEL, &outside) && draw_count == outside_draws);
    const unsigned sprites_before = sprite.calls;
    expect("no sprite outside", !recomp_hud_sprite_draw(1u, 0, 0) && sprite.calls == sprites_before);
    recomp_runtime.fpu_top = 5u;
    *recomp_memory_u32(TEXT_VARS) = 0x77u;
    *recomp_memory_u32(NEWLINE_SCRATCH) = 0x66u;
    expect("measure outside", recomp_hud_text_width("ABC", RECOMP_HUD_TEXT_LABEL, NULL) == 14);
    expect("measure keeps the x87 stack", recomp_runtime.fpu_top == 5u);
    expect("measure outside leaves the queue", *recomp_memory_u32(QUEUE_TAIL) == tail_at_start &&
        *recomp_memory_u32(NODE_ALLOC) == 0x0089c178u && *recomp_memory_u32(LAYER_TAIL) == 0x0089c130u &&
        *recomp_memory_u32(TEXT_VARS) == 0x77u && *recomp_memory_u32(NEWLINE_SCRATCH) == 0x66u);

    recomp_hud_text_remove_draw(scenario_draw);
}

static void ready_checks(void)
{
    begin(NULL);
    expect("ready", recomp_hud_text_ready());
    *recomp_memory_u32(INIT_PENDING) = 1u;
    expect("not ready before the UI initialises", !recomp_hud_text_ready());
    expect("width before init", recomp_hud_text_width("A", RECOMP_HUD_TEXT_LABEL, NULL) == -1);
    *recomp_memory_u32(INIT_PENDING) = 0u;
    memset(recomp_memory(FONT_LINE, 2u), 0, 2u);
    expect("font not ready", !recomp_hud_text_ready());
    expect("width before font", recomp_hud_text_width("A", RECOMP_HUD_TEXT_LABEL, NULL) == -1);
    expect("height before font", recomp_hud_text_height(1.0f) == -1);
}

static void demo_checks(void)
{
    /* The demo is a callback; Sparring and Training only. */
    begin("1");
    *recomp_memory(BATTLE, 1u) = 3u;
    present();
    expect("demo off in other modes", draw_count == 0u);
    *recomp_memory(BATTLE, 1u) = 9u;
    present();
    expect("demo in Sparring", draw_count == 8u && draws[0].digits == 0 && draws[5].digits == 1 && draws[7].digits == 1);
    expect("demo list restored", *recomp_memory_u32(QUEUE_TAIL) == tail_at_start);
    draw_count = 0u;
    *recomp_memory(BATTLE, 1u) = 10u;
    present();
    expect("demo in Training", draw_count == 8u);
    draw_count = 0u;
    *recomp_memory(BATTLE, 1u) = 3u;
    begin("2");
    *recomp_memory(BATTLE, 1u) = 3u;
    present();
    expect("demo in every scene", draw_count == 8u);
    begin("3");
    draw_count = 0u;
    present();
    expect("demo with host text", draw_count == 14u);
    begin("0");
    present();
    expect("demo off", draw_count == 0u && flushes == 1u);
    begin("1");
    begin(NULL);
    present();
    expect("demo removed by a reinstall", draw_count == 0u);
}

static void hidden_draw_skip_checks(void)
{
    begin(NULL);
    expect("hidden skip add draw", recomp_hud_text_add_draw(host_draw));
    host_text = "A";
    const uint32_t esp_before = recomp_runtime.registers.esp;
    const unsigned draws_before = draw_count;
    const unsigned flushes_before = flushes;
    *recomp_memory_u32(FLUSH_WRITE) = 0u;

    /* Hidden frame: returns before frame_mark update, callbacks and sub_000B0600,
       with exact cdecl RET (+4) stack cleanup. */
    skip_hidden_draw = true;
    present();
    expect("hidden skip advances esp by 4", recomp_runtime.registers.esp == esp_before + 4u);
    expect("hidden skip runs no callbacks or flush", draw_count == draws_before && flushes == flushes_before);
    expect("hidden skip leaves flush write untouched", *recomp_memory_u32(FLUSH_WRITE) == 0u);

    /* Visible frame on the same swap counter still runs because frame_mark was not bumped. */
    skip_hidden_draw = false;
    recomp_runtime.registers.esp = esp_before;
    hook()();
    expect("visible after hidden draws and flushes", draw_count > draws_before && flushes == flushes_before + 1u);
    expect("visible after hidden writes flush", *recomp_memory_u32(FLUSH_WRITE) == 0x1001u);
    recomp_hud_text_remove_draw(host_draw);
}

int main(void)
{
    RecompHudTextStyle defaults;

    begin(NULL);
    recomp_hud_text_style(&defaults);
    expect("default label colour", defaults.label == RECOMP_HUD_TEXT_ARGB_LABEL);
    expect("default value colour", defaults.value == RECOMP_HUD_TEXT_ARGB_VALUE);
    expect("default positive colour", defaults.positive == RECOMP_HUD_TEXT_ARGB_POSITIVE);
    expect("default negative colour", defaults.negative == RECOMP_HUD_TEXT_ARGB_NEGATIVE);
    expect("default scale", defaults.scale > 0.89f && defaults.scale < 0.91f);
    expect("default layer", defaults.layer == RECOMP_HUD_TEXT_LAYER);
    expect("default face", defaults.face == RECOMP_HUD_TEXT_LETTERS);
    expect("font ready", recomp_hud_text_ready());

    hook_checks();
    ready_checks();
    demo_checks();
    hidden_draw_skip_checks();

    if (failures == 0) puts("game hud text tests passed");
    return failures != 0;
}
