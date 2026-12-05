/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "combo_hud.h"
#include "frame_meter.h"
#include "hit_voice.h"
#include "kernel_abi.h"
#include "runner_assets.h"
#include "texture_upscale.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The lone hit the game shows no combo counter for: its damage is the one the
   attack routine (0x1159f0) added to the defender's pending damage, shown for
   64 frames on the counter's row, until the game's own combo damage takes the
   line over. Synthetic guest memory and sprite draws stand in for the game. */

enum {
    BATTLE_MODE = 0x0087cfa0u,
    LIFE = 0x0087ae54u,
    SIDE_STRIDE = 0x94u,
    HUD_Y = 0x008a2f4cu,
    COUNTER_HITS = 0x008a212cu,
    COUNTER_TIMER = 0x008a2138u,
    COUNTER_STRIDE = 0x10u,
    COMBO_DAMAGE = 0x00df4a04u,
    DIGIT_SPRITE = 0x100a7u,
    LINE = 22u,
    ROW = 0x58u,
    STACK = 0x00100000u,
    ATTACK_DAMAGE = 0x001159f0u,
    POPUPS_FIRST = 0x000b8ae0u,
    POPUPS_LAST = 0x000b8810u,
    SPRITE = 0x00075a50u,
    MOVE_START = 0x0010cce0u,
    HIT_PASS = 0x00107170u,
    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_DAMAGE = 0x0087ae56u,
    FRAME_FIGHTER_STRIDE = 0x94u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_SECTIONS = 0x008a3cf8u,
    MOVE_TABLE = 0x00500000u,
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
uint8_t *recomp_fast_ram;    /* NULL: every access goes through recomp_memory */
static uint8_t game[0x2800]; /* 0x87ae00: mode, life, demo flag */
static uint8_t hud[0x2600];  /* 0x8a0980: origin, counter, HUD y */
static uint8_t scale[4];     /* 0x415994: the counter's 0.88 */
static uint8_t combo[0x10];  /* 0xdf4a00: the combo's damage */
static uint8_t critical[2];  /* 0xdf38c0: the critical stun flags */
static uint8_t counter_level[2]; /* 0xdf3c30: the counter level of the hit each side took */
static uint8_t stack[0x200];
static uint8_t sections[0x100];  /* 0x8a3cf8: the character data sections' pointers */
static uint8_t moves[0x400];     /* 0x500000: a character's move records */

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if ((address & 0xfc000000u) == 0x80000000u) address &= 0x03ffffffu; /* the cached window */
    if (address >= STACK && address + width <= STACK + sizeof stack) return stack + (address - STACK);
    if (address >= 0x0087ae00u && address + width <= 0x0087ae00u + sizeof game)
        return game + (address - 0x0087ae00u);
    if (address >= 0x008a0980u && address + width <= 0x008a0980u + sizeof hud)
        return hud + (address - 0x008a0980u);
    if (address >= 0x00415994u && address + width <= 0x00415994u + sizeof scale)
        return scale + (address - 0x00415994u);
    if (address >= FRAME_SECTIONS && address + width <= FRAME_SECTIONS + sizeof sections)
        return sections + (address - FRAME_SECTIONS);
    if (address >= MOVE_TABLE && address + width <= MOVE_TABLE + sizeof moves)
        return moves + (address - MOVE_TABLE);
    if (address >= 0x00df38c0u && address + width <= 0x00df38c0u + sizeof critical)
        return critical + (address - 0x00df38c0u);
    if (address >= 0x00df3c30u && address + width <= 0x00df3c30u + sizeof counter_level)
        return counter_level + (address - 0x00df3c30u);
    if (address >= 0x00df4a00u && address + width <= 0x00df4a00u + sizeof combo)
        return combo + (address - 0x00df4a00u);
    fprintf(stderr, "unexpected guest access %08x\n", address);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

/* ---- Guest routines the HUD calls ------------------------------------- */

static unsigned attack_defender, attack_amount;

/* As 0x1159f0: the attack routine adds its damage to the defender's pending
   damage (life record + 2), which 0x119420 then lands. */
void sub_001159F0(void)
{
    uint16_t *pending = recomp_memory_u16(LIFE + SIDE_STRIDE * attack_defender + 2u);
    *pending = (uint16_t)(*pending + attack_amount);
}

void sub_000B8AE0(void) {}
void sub_000B8810(void) {}
void sub_000B11E0(void) {}
void sub_0010CCE0(void) {}
void sub_00107170(void) {}
void recomp_hit_voice_pump(void) {}

/* The label needs the fight's loaded pages, which a synthetic test has not. */
bool recomp_game_sprite(uint32_t id, int height, RecompGameSprite *sprite)
{
    (void)id;
    (void)height;
    (void)sprite;
    return false;
}
uint8_t recomp_game_sprite_index(const RecompGameSprite *sprite, int x, int y)
{
    (void)sprite;
    (void)x;
    (void)y;
    return 0u;
}
static bool runner_area; /* the frame meter's bars need one; the DAMAGE label tests do not have it */
uint32_t recomp_runner_palette(uint32_t *colours)
{
    if (!runner_area) return 0u; /* no runner asset area: the DAMAGE label is never made */
    *colours = MOVE_TABLE + 0x300u;
    return 1u;
}
void recomp_runner_sprite(unsigned slot, unsigned log_width, unsigned log_height, uint32_t palette)
{
    (void)slot;
    (void)log_width;
    (void)log_height;
    (void)palette;
}
uint32_t recomp_runner_sprite_texels(unsigned slot) { (void)slot; return 0u; }
bool recomp_texture_upscale_exclude(uint32_t address) { (void)address; return true; }
void recomp_texture_upscale_include(uint32_t address) { (void)address; }
void recomp_runner_sprite_size(unsigned slot, int width, int height)
{
    (void)slot;
    (void)width;
    (void)height;
}
void recomp_runner_sprite_pixels(unsigned slot, const uint8_t *pixels)
{
    (void)slot;
    (void)pixels;
}
bool recomp_d3d_texture_resolve_cpu_address(uint32_t locked_address, uint32_t *cpu_address)
{
    (void)locked_address;
    (void)cpu_address;
    return false;
}

/* The frame data panel draws through the game's HUD text, which this test
   replaces with a recorder: the callback it registers, and each run it draws. */
static RecompHudTextDrawFn panel_draw;
typedef struct PanelRun {
    char text[96], value[12];
    int x, y;
    RecompHudTextTone tone;
    float scale;
} PanelRun;
static PanelRun panel_runs[8];
static unsigned panel_run_count;
static float panel_line_scale; /* the scale the last row height was asked at */

bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw) { panel_draw = draw; return true; }
void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw) { if (panel_draw == draw) panel_draw = NULL; }
void recomp_hud_text_style(RecompHudTextStyle *style) { memset(style, 0, sizeof *style); style->scale = 0.9f; }
int recomp_hud_text_height(float scale) { panel_line_scale = scale; return 16; }
static unsigned meter_sprite_draws; /* the frame meter's bars */
bool recomp_hud_sprite_draw(uint32_t sprite_id, int x, int y)
{
    (void)sprite_id; (void)x; (void)y;
    ++meter_sprite_draws;
    return true;
}
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)tone; (void)style;
    return (int)strlen(text) * 7;
}
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    PanelRun *run = &panel_runs[panel_run_count++];
    snprintf(run->text, sizeof run->text, "%s", text);
    run->value[0] = '\0'; run->x = x; run->y = y; run->tone = tone; run->scale = style->scale;
    return true;
}
bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width, RecompHudTextTone tone,
    const RecompHudTextStyle *style)
{
    (void)width;
    if (*label == '\0') return false;
    PanelRun *run = &panel_runs[panel_run_count++];
    snprintf(run->text, sizeof run->text, "%s", label);
    snprintf(run->value, sizeof run->value, "%s", value);
    run->x = x; run->y = y; run->tone = tone; run->scale = style->scale;
    return true;
}

/* ---- What the HUD draws ----------------------------------------------- */

typedef struct SpriteDraw {
    unsigned id, x, y;
} SpriteDraw;
static SpriteDraw draws[16];
static unsigned draw_count;

/* The sprite call's record, as 0x75a50 reads it from the pushed argument. */
void recomp_dispatch_indirect_site(uint32_t guest_address, uint32_t saved_esp, const char *site, int line)
{
    (void)saved_esp;
    (void)site;
    (void)line;
    if (guest_address != SPRITE) return;
    const uint32_t record = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const uint32_t packed = *recomp_memory_u32(record + 4u);
    if (draw_count >= sizeof draws / sizeof draws[0]) abort();
    draws[draw_count].id = *recomp_memory_u32(record);
    draws[draw_count].x = packed & 0xfffu;
    draws[draw_count].y = packed >> 12 & 0xfffu;
    ++draw_count;
}

static int digit_at(unsigned x, unsigned y)
{
    for (unsigned i = 0u; i < draw_count; ++i)
        if (draws[i].id >= DIGIT_SPRITE && draws[i].id <= DIGIT_SPRITE + 9u && draws[i].x == x &&
            draws[i].y == y)
            return (int)(draws[i].id - DIGIT_SPRITE);
    return -1;
}

static unsigned digit_draws(void)
{
    unsigned count = 0u;
    for (unsigned i = 0u; i < draw_count; ++i)
        if (draws[i].id >= DIGIT_SPRITE && draws[i].id <= DIGIT_SPRITE + 9u) ++count;
    return count;
}

/* ---- Synthetic guest state -------------------------------------------- */

static void put_u16(uint32_t address, uint16_t value) { memcpy(recomp_memory(address, 2u), &value, 2u); }
static void put_u32(uint32_t address, uint32_t value) { memcpy(recomp_memory(address, 4u), &value, 4u); }

static void set_hits(unsigned side, unsigned hits)
{
    *recomp_memory_u32(COUNTER_HITS + COUNTER_STRIDE * side) = hits;
}

static void set_timer(unsigned side, uint32_t frames)
{
    *recomp_memory_u32(COUNTER_TIMER + COUNTER_STRIDE * side) = frames;
}

static void set_combo_damage(unsigned side, unsigned damage)
{
    const uint16_t value = (uint16_t)damage;
    memcpy(recomp_memory(COMBO_DAMAGE + 4u * (1u - side), 2u), &value, 2u);
}

static void begin(bool online)
{
    memset(game, 0, sizeof game);
    memset(hud, 0, sizeof hud);
    memset(combo, 0, sizeof combo);
    memset(stack, 0, sizeof stack);
    memset(sections, 0, sizeof sections);
    memset(moves, 0, sizeof moves);
    memset(critical, 0, sizeof critical);
    recomp_runtime.registers.esp = STACK + sizeof stack - 0x10u;
    recomp_runtime.registers.eax = 0u;
    recomp_combo_hud_install();
    recomp_combo_hud_set_enabled(!online); /* the runner turns it off online */
}

/* One presented frame of the panel in Sparring; false with no callback. */
static bool draw_panel(void)
{
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    panel_run_count = 0u;
    meter_sprite_draws = 0u;
    if (panel_draw == NULL) return false;
    panel_draw();
    return true;
}

/* The two rows, then the frame meter: its bars, and its summary line (the
   fourth run) under the rows. */
static bool panel_drew_meter(void)
{
    return panel_run_count == 4u && meter_sprite_draws == 1u && panel_runs[3].y > panel_runs[2].y;
}

/* The advantage the meter's summary line (the panel's fourth run) shows; INT_MIN when it shows none. */
static int meter_advantage(void)
{
    const char *at = strstr(panel_runs[3].text, "Advantage ");
    return at != NULL ? atoi(at + 10) : INT_MIN;
}

static void hit(unsigned defender, unsigned damage)
{
    attack_defender = defender;
    attack_amount = damage;
    recomp_combo_hud_lookup_manual(ATTACK_DAMAGE)();
}

static void frame(void)
{
    draw_count = 0u;
    recomp_combo_hud_lookup_manual(POPUPS_FIRST)();
    recomp_combo_hud_lookup_manual(POPUPS_LAST)();
}

int main(void)
{
    /* A lone hit: the game draws no counter for it, so its damage takes the
       counter's own row, its digits where a single-digit counter's are. */
    begin(false);
    hit(1u, 12u);
    frame();
    expect("a lone hit shows its damage", digit_at(48u, ROW) == 1 && digit_at(67u, ROW) == 2);
    expect("a lone hit shows nothing else", digit_draws() == 2u);

    /* It lasts 64 frames: this one and 63 more. */
    for (unsigned i = 1u; i <= 63u; ++i) frame();
    expect("a lone hit lasts 64 frames", digit_at(48u, ROW) == 1);
    frame();
    expect("a lone hit ends", digit_draws() == 0u);

    /* A stale hit count from an earlier combo does not shift its digits: side
       1's counter ends at 491 + 48, and a lone hit starts there too. */
    begin(false);
    set_hits(1u, 15u);
    hit(0u, 7u);
    frame();
    expect("a lone hit ignores an earlier combo's hits", digit_at(539u, ROW) == 7 && digit_draws() == 1u);

    /* The other side's lone hit ends under its own counter. */
    begin(false);
    hit(0u, 34u);
    frame();
    expect("side 1's lone hit", digit_at(539u, ROW) == 3 && digit_at(558u, ROW) == 4);

    /* A second hit makes a combo: the game's own damage takes the line over,
       one row lower, and the lone hit does not come back when it ends. */
    begin(false);
    hit(1u, 12u);
    frame();
    expect("the lone hit shows first", digit_at(48u, ROW) == 1);
    set_hits(0u, 2u);
    set_timer(0u, 40u);
    set_combo_damage(0u, 24u);
    frame();
    expect("the combo's damage takes the line over", digit_at(48u, ROW + LINE) == 2 &&
        digit_at(67u, ROW + LINE) == 4);
    expect("the lone hit does not stay", digit_draws() == 2u);
    set_timer(0u, 0u);
    frame();
    expect("the lone hit does not return", digit_draws() == 0u);

    /* Ten or more hits still move a running counter's digits, as before. */
    begin(false);
    set_hits(1u, 12u);
    set_timer(1u, 9u);
    set_combo_damage(1u, 34u);
    frame();
    expect("a ten-hit counter ends its side's digits under the counter",
        digit_at(520u, ROW + LINE) == 3 && digit_at(539u, ROW + LINE) == 4);

    /* A newer lone hit replaces the one showing, and restarts its 64 frames. */
    begin(false);
    hit(1u, 12u);
    frame();
    hit(1u, 7u);
    frame();
    expect("a newer lone hit replaces the last", digit_at(48u, ROW) == 7 && digit_draws() == 1u);

    /* Sparring and online keep the game's own HUD. */
    begin(false);
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    hit(1u, 12u);
    frame();
    expect("sparring shows no lone hit", digit_draws() == 0u);
    begin(true);
    hit(1u, 12u);
    frame();
    expect("online shows no lone hit", digit_draws() == 0u);

    /* Frame data: the move's frames are the game's own per-move record, and
       the advantage comes from the live free frames. */
    runner_area = true;
    begin(false);
    runner_area = false;
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(false);
    RecompFrameDataSample s;
#define SAMPLE() do { recomp_combo_hud_frame_sample(&s); \
    memset(s.started, 0, sizeof s.started); memset(s.connected, 0, sizeof s.connected); } while (0)
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 3u;
    s.record[0][0] = 13u; s.record[0][1] = 2u; s.record[0][2] = 25u;
    SAMPLE();                                    /* frame 1: the move starts */
    SAMPLE();                                    /* frame 2 */
    s.damage[1] = 12u; s.state[1] = 9u;          /* the damage counter rises: a contact */
    SAMPLE();                                    /* frame 3 */
    SAMPLE();                                    /* frame 4: the defender's class says a hit */
    s.state[0] = 0u;                              /* the move ends; the attacker is free */
    SAMPLE();                                    /* frame 5 */
    s.state[1] = 9u;                             /* still in hit stun */
    SAMPLE();                                    /* frame 6 */
    s.state[1] = 0u;                              /* the defender's class changes now */
    SAMPLE();                                    /* frame 7: its free frame is the one before */
    const RecompFrameDataMove *m = recomp_combo_hud_frame_data(0u);
    expect("frame data startup", m != NULL && m->valid && m->move == 0x2a5u && m->startup == 13u);
    expect("frame data active", m != NULL && m->active == 2u);
    expect("frame data recovery", m != NULL && m->recovery == 25u);
    expect("frame data hit advantage", m != NULL && m->outcome == RECOMP_FRAME_DATA_HIT && m->advantage == 2);
    RecompFrameDataText text;
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data hit text", strcmp(text.frames, "P1  Str 13  Act 2  Rcv 25") == 0 &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "+2") == 0 &&
        text.tone == RECOMP_HUD_TEXT_POSITIVE);
    /* P1's frames and its plus in the game's blue; P2 has no move yet. */
    expect("frame data draws the plus in blue", draw_panel() && panel_drew_meter() &&
        strcmp(panel_runs[0].text, text.frames) == 0 && panel_runs[0].tone == RECOMP_HUD_TEXT_LABEL &&
        strcmp(panel_runs[1].text, "On Hit") == 0 && strcmp(panel_runs[1].value, "+2") == 0 && meter_advantage() == 2 &&
        panel_runs[1].tone == RECOMP_HUD_TEXT_POSITIVE && panel_runs[1].y == panel_runs[0].y &&
        strcmp(panel_runs[2].text, "P2  No Move Yet") == 0 && panel_runs[2].y > panel_runs[0].y);
    /* Rows, results and the row height all use the panel's own scale, under the info bar's 0.9. */
    expect("frame data draws at its own scale", panel_runs[0].scale == 0.75f && panel_runs[1].scale == 0.75f &&
        panel_runs[2].scale == 0.75f && panel_line_scale == 0.75f);
    /* The last move's result goes when the next move starts: it shows no
       outcome, never an empty one, until the move connects. */
    s.started[0] = 1u; s.move[0] = 0x2a6u; s.state[0] = 3u;
    s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 12u;
    SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data next move drops the last result", text.outcome[0] == '\0' && text.value[0] == '\0' &&
        strcmp(text.frames, "P1  Str 9  Act 1  Rcv 12") == 0);

    /* Zero is neutral. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a7u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();                                    /* frame 1 */
    s.damage[1] = 7u; s.state[1] = 9u;           /* contact */
    SAMPLE();                                    /* frame 2 */
    SAMPLE();                                    /* frame 3: a hit */
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();                                    /* frame 4: both classes change; both free frames are 3 */
    const RecompFrameDataMove *even = recomp_combo_hud_frame_data(0u);
    expect("frame data zero advantage", even != NULL && even->outcome == RECOMP_FRAME_DATA_HIT &&
        even->advantage == 0);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data zero text", strcmp(text.outcome, "On Hit") == 0 &&
        strcmp(text.value, "0") == 0 && text.tone == RECOMP_HUD_TEXT_VALUE);

    /* A contact with no reaction at all is a whiff: the panel keeps the
       move's frames with no result. P2's move here. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    s.damage[0] = 5u;                            /* a contact; the defender stays idle */
    SAMPLE();                                    /* frame 2 */
    SAMPLE();                                    /* frame 3: no reaction */
    s.state[1] = 0u;
    SAMPLE();                                    /* frame 4 */
    const RecompFrameDataMove *whiff = recomp_combo_hud_frame_data(1u);
    expect("frame data: a contact with no reaction shows no result",
        whiff != NULL && whiff->startup == 15u && whiff->outcome == RECOMP_FRAME_DATA_NONE);

    /* A guarded hit: no damage, the defender enters the guard stun, class 7,
       and the class change is attributed to the frame before it is seen. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    SAMPLE();                                    /* frame 2 */
    s.state[0] = 7u; s.move[0] = 0x1f0u;         /* P1 guards: no damage rises */
    SAMPLE();                                    /* frame 3: the contact is the class change */
    SAMPLE();                                    /* frame 4: a guard */
    s.state[0] = 0u;                              /* the guard stun ends; its free frame is the one before */
    SAMPLE();                                    /* frame 5 */
    s.state[1] = 0u;                              /* the attacker is free */
    SAMPLE();                                    /* frame 6 */
    const RecompFrameDataMove *guard = recomp_combo_hud_frame_data(1u);
    expect("frame data guard startup", guard != NULL && guard->startup == 15u);
    expect("frame data guard recovery", guard != NULL && guard->active == 3u && guard->recovery == 21u);
    expect("frame data guard advantage", guard != NULL &&
        guard->outcome == RECOMP_FRAME_DATA_GUARD && guard->advantage == -1);
    recomp_combo_hud_frame_data_text(1u, &text);
    expect("frame data guard text", strcmp(text.frames, "P2  Str 15  Act 3  Rcv 21") == 0 &&
        strcmp(text.outcome, "On Guard") == 0 && strcmp(text.value, "-1") == 0 &&
        text.tone == RECOMP_HUD_TEXT_NEGATIVE);
    expect("frame data draws the guard minus in red", draw_panel() && panel_drew_meter() &&
        strcmp(panel_runs[0].text, "P1  No Move Yet") == 0 && strcmp(panel_runs[2].value, "-1") == 0 && meter_advantage() == -1 &&
        panel_runs[2].tone == RECOMP_HUD_TEXT_NEGATIVE && strcmp(panel_runs[2].text, "On Guard") == 0);
    expect("frame data: the guarding side starts no move", !recomp_combo_hud_frame_data(0u)->valid);

    /* The same move, hitting: the defender enters class 9 and the result is a
       number on hit, never a guard (P2's attacker, a minus of 1). */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    SAMPLE();                                    /* frame 2 */
    s.damage[0] = 5u; s.state[0] = 9u;           /* a contact; P1 takes the damage */
    SAMPLE();                                    /* frame 3 */
    SAMPLE();                                    /* frame 4: a hit */
    s.state[0] = 0u;                              /* the stun ends; its free frame is the one before */
    SAMPLE();                                    /* frame 5 */
    s.state[1] = 0u;                              /* the attacker is free */
    SAMPLE();                                    /* frame 6 */
    const RecompFrameDataMove *block = recomp_combo_hud_frame_data(1u);
    expect("frame data hit startup", block != NULL && block->startup == 15u);
    expect("frame data hit active", block != NULL && block->active == 3u);
    expect("frame data hit recovery", block != NULL && block->recovery == 21u);
    expect("frame data class 9 hit advantage", block != NULL &&
        block->outcome == RECOMP_FRAME_DATA_HIT && block->advantage == -1);
    recomp_combo_hud_frame_data_text(1u, &text);
    expect("frame data class 9 hit text", strcmp(text.frames, "P2  Str 15  Act 3  Rcv 21") == 0 &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "-1") == 0 &&
        text.tone == RECOMP_HUD_TEXT_NEGATIVE);
    expect("frame data draws the minus in red", draw_panel() && panel_drew_meter() &&
        strcmp(panel_runs[0].text, "P1  No Move Yet") == 0 && strcmp(panel_runs[2].value, "-1") == 0 && meter_advantage() == -1 &&
        panel_runs[2].tone == RECOMP_HUD_TEXT_NEGATIVE && strcmp(panel_runs[2].text, "On Hit") == 0);
    *recomp_memory(BATTLE_MODE, 1u) = 0u;
    panel_run_count = 0u;
    panel_draw();
    expect("frame data draws nothing outside Sparring", panel_run_count == 0u);
    /* Outside modes 9 and 10 the meter resets and does not record stale exchanges. */
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    expect("frame meter does not record outside Sparring", recomp_frame_meter_length() == 0u);
    *recomp_memory(BATTLE_MODE, 1u) = 9u;

    /* Off, and online, the panel follows nothing and draws nothing. */
    recomp_combo_hud_set_frame_data(false);
    expect("frame data off removes the draw callback", panel_draw == NULL);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x321u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    expect("frame data off", recomp_combo_hud_frame_data(0u)->valid == false);
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(true);
    s.started[0] = 1u;
    SAMPLE();
    expect("frame data online", recomp_combo_hud_frame_data(0u)->valid == false && panel_draw == NULL);
    recomp_combo_hud_set_frame_data_online(false);

    /* A measurement ends without a result when it stops meaning its move's
       frame data: the attacker starting another move before it is free, the
       defender acting for itself, or a contact with no move behind it. Each
       leaves the move's frames on the panel and no outcome. */
#define CONTACT_AT(move_id, defender, defender_class, level) do { \
        recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true); \
        memset(&s, 0, sizeof s); \
        s.started[0] = 1u; s.move[0] = (move_id); s.state[0] = 3u; \
        s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u; \
        SAMPLE(); \
        s.damage[defender] = 7u; s.state[defender] = (defender_class); \
        s.counter[defender] = (level); \
        SAMPLE(); \
        SAMPLE(); } while (0)
#define CONTACT(move_id, defender, defender_class) CONTACT_AT(move_id, defender, defender_class, 0u)
#define CONTACT_AND_HIT(move_id, defender) CONTACT(move_id, defender, 9u)
    CONTACT_AND_HIT(0x10u, 1u);
    s.started[0] = 1u; s.move[0] = 0x11u;           /* a string: the next move before the first is free */
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a new move before free drops the measure",
        recomp_combo_hud_frame_data(0u)->move == 0x11u && recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT_AND_HIT(0x10u, 1u);
    s.state[1] = 3u; SAMPLE();                      /* the defender attacks out of its stun */
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: the defender acting drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 10u; SAMPLE();                     /* the attacker is struck out of its move: a trade */
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: an attacker struck out of its move drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* The stray advantage: the attacker is long free, the defender is struck
       again with no move of the attacker's under way (a hazard or a dummy's
       reset) and falls for 90 frames. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 0u; SAMPLE();                      /* the attacker is free: 5 frames in */
    s.state[1] = 0u; SAMPLE();                      /* and the defender, a +1 hit; a fresh stray hit follows */
    expect("frame data: the real hit is measured", recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT);
    const int measured = recomp_combo_hud_frame_data(0u)->advantage;
    s.damage[1] = 20u; s.state[1] = 9u; SAMPLE();  /* damage rises with the attacker idle */
    SAMPLE();
    for (unsigned i = 0u; i < 90u; ++i) SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a stray hit after the attacker is free shows no advantage",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == measured);

    /* A contact while a measure is armed and the attacker is idle spoils it. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 0u; SAMPLE();
    s.damage[1] = 30u; s.state[1] = 9u; SAMPLE();  /* struck again before the defender recovers */
    s.state[1] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a second contact with the attacker idle drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* The watch gives up 240 frames after the contact: a stun freed on frame
       240 is measured, one freed a frame later is not. */
    for (unsigned late = 0u; late < 2u; ++late) {
        CONTACT_AND_HIT(0x10u, 1u);                 /* frames 1-3; the contact is frame 2 */
        s.state[0] = 0u; SAMPLE();                  /* frame 4: the attacker is free */
        s.state[1] = 9u;
        for (unsigned frame_no = 5u; frame_no < 242u + late; ++frame_no) SAMPLE();
        s.state[1] = 0u; SAMPLE();                  /* frame 242 or 243 */
        const RecompFrameDataMove *timed = recomp_combo_hud_frame_data(0u);
        if (late == 0u)
            expect("frame data: a stun freed within 240 frames is measured",
                timed->outcome == RECOMP_FRAME_DATA_HIT && timed->advantage == 238);
        else
            expect("frame data: a stun still held after 240 frames is dropped",
                timed->outcome == RECOMP_FRAME_DATA_NONE);
    }

    /* A plain hit is the defender in class 9 for one reaction move, and a
       critical-stun recovery in class 8 is measured the same way; a hit
       that chains onto another reaction or on into a knockdown is not an
       advantage. */
    CONTACT(0x10u, 1u, 8u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a class 8 hit is measured", recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.move[1] = 0x1eeu; SAMPLE();                    /* the stun moves on to another reaction */
    s.state[1] = 12u; SAMPLE();                      /* and a knockdown */
    s.state[1] = 0u; s.move[1] = 0u; SAMPLE();
    expect("frame data: a hit that chains onto another reaction is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 12u; SAMPLE();                      /* a hit stun that ends on the floor */
    s.state[1] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a class 9 hit that ends in a knockdown is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* A hit with no advantage to measure is labelled, as Free Step Dodge's
       frame data does: a defender thrown or launched (class 10 or 11) is KND
       at once, and so is a hit stun that ends on the floor. */
    for (unsigned thrown = 10u; thrown <= 11u; ++thrown) {
        CONTACT(0x10u, 1u, thrown);
        recomp_combo_hud_frame_data_text(0u, &text);
        expect("frame data: a thrown or launched defender is a knockdown",
            recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN &&
            strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "KND") == 0);
        s.state[0] = 0u; SAMPLE();
        s.state[1] = 12u; SAMPLE();                  /* later frames change nothing */
        s.state[1] = 0u; SAMPLE();
        expect("frame data: a knockdown result stays", recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);
    }

    CONTACT(0x10u, 1u, 9u);
    s.state[1] = 9u; SAMPLE();
    s.state[1] = 12u; SAMPLE();                      /* the hit stun ends on the floor */
    s.state[0] = 0u; SAMPLE();
    expect("frame data: a hit stun that ends in a knockdown is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* A critical stun is CR whatever its class, and is not a number. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x10u; s.state[0] = 3u; s.record[0][0] = 10u;
    SAMPLE();
    s.damage[1] = 7u; s.state[1] = 8u;
    SAMPLE();
    s.critical[1] = 1u;                              /* the game flags the critical stun with the reaction */
    SAMPLE();
    s.critical[1] = 0u;
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a critical stun is CR",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "CR") == 0);

    /* A guard that chains onto another reaction (a guard break) or on into a
       knockdown is not an advantage, and a guard never ends in KND. */
    recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x10u; s.state[0] = 3u; s.record[0][0] = 10u;
    SAMPLE();
    s.state[1] = 7u; s.move[1] = 0x1f0u; SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.move[1] = 0x1eeu; s.state[1] = 9u; SAMPLE();
    s.state[1] = 12u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a guard that chains into a knockdown is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A hit stun that moves into a thrown class on another move is dropped. */
    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 10u; s.move[1] = 0x1efu; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a hit stun that ends thrown is not an advantage",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Counter hits: the game's counter level on the defender (0xdf3c30) is
       1 for a high counter hit and 2 or 4 for a counter hit, and 3 (a hit on
       a stunned fighter) or 0 are plain hits. The tag follows the result. */
    for (unsigned level = 0u; level <= 4u; ++level) {
        CONTACT_AT(0x10u, 1u, 9u, level);
        s.state[0] = 0u; SAMPLE();
        s.state[1] = 0u; SAMPLE();
        recomp_combo_hud_frame_data_text(0u, &text);
        const char *tag = level == 1u ? " HCH" : level == 2u || level == 4u ? " CH" : "";
        const RecompFrameDataCounter want_counter = level == 1u ? RECOMP_FRAME_DATA_COUNTER_HCH
            : level == 2u || level == 4u ? RECOMP_FRAME_DATA_COUNTER_CH
            : RECOMP_FRAME_DATA_COUNTER_NORMAL;
        char want[16];
        snprintf(want, sizeof want, "+1%s", tag);
        expect("frame data: the counter level tags the hit",
            recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
            recomp_combo_hud_frame_data(0u)->counter == want_counter &&
            strcmp(text.value, want) == 0);
    }

    /* A critical stun and a knockdown carry the tag too. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x10u; s.state[0] = 3u; s.record[0][0] = 10u;
    SAMPLE();
    s.damage[1] = 7u; s.state[1] = 8u; s.counter[1] = 1u;
    SAMPLE();
    s.critical[1] = 1u;
    SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a critical stun carries the tag", strcmp(text.value, "CR HCH") == 0);
    CONTACT_AT(0x10u, 1u, 10u, 2u);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a knockdown carries the tag", strcmp(text.value, "KND CH") == 0);

    /* A hit chain that moves on to another reaction move is still dropped. */
    CONTACT(0x10u, 1u, 9u);
    s.move[1] = 0x1eeu; s.state[1] = 9u; SAMPLE();
    s.state[1] = 12u; SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a hit chain onto another reaction is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A move whose class changes a frame after its start is still tracked,
       and so is one the game set without fighter_move_start. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x20u; s.state[0] = 0u;     /* the start before the class is an attack */
    s.record[0][0] = 12u; s.record[0][1] = 3u; s.record[0][2] = 18u;
    SAMPLE();
    expect("frame data: a start before the class tracks nothing yet", recomp_combo_hud_frame_data(0u)->valid == false);
    s.state[0] = 3u;
    SAMPLE();
    expect("frame data: the class following a start tracks the move",
        recomp_combo_hud_frame_data(0u)->valid && recomp_combo_hud_frame_data(0u)->move == 0x20u &&
        recomp_combo_hud_frame_data(0u)->startup == 12u);
    s.move[0] = 0x21u; s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 14u;
    SAMPLE();                                                    /* the id changed with no start */
    expect("frame data: a new move id without a start is a new move",
        recomp_combo_hud_frame_data(0u)->move == 0x21u && recomp_combo_hud_frame_data(0u)->startup == 9u);

    /* Guard contacts. A guarded string: the defender is still in class 7 when
       the next move's hit is guarded, so only its new reaction move marks the
       contact, and the result is the second move's. */
#define FRESH(side, move_id) do { \
        recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true); \
        memset(&s, 0, sizeof s); \
        s.started[side] = 1u; s.move[side] = (move_id); s.state[side] = 3u; \
        s.record[side][0] = 15u; s.record[side][1] = 3u; s.record[side][2] = 21u; } while (0)
    FRESH(1, 0x2b0u);
    SAMPLE();                                    /* frame 1 */
    s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* frame 2: the first guard */
    s.started[1] = 1u; s.move[1] = 0x2b1u;       /* the string's second move, while P1 is still guarding */
    SAMPLE();                                    /* frame 3 */
    s.started[0] = 1u; s.move[0] = 0x1f1u;       /* its hit is guarded: a new reaction, still class 7 */
    SAMPLE();                                    /* frame 4 */
    SAMPLE();                                    /* frame 5: a guard */
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();                                    /* frame 6 */
    expect("frame data: the second guarded hit of a string is a new guard",
        recomp_combo_hud_frame_data(1u)->move == 0x2b1u && recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(1u)->advantage == 0);

    /* The connected flag armed the contact a frame before the guard shows: the
       class-7 check must not restart it, or the one-frame guard is dropped. */
    FRESH(0, 0x2a5u);
    SAMPLE();                                    /* frame 1 */
    s.connected[1] = 1u;
    SAMPLE();                                    /* frame 2: the flag */
    s.state[0] = 0u; s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();                                    /* frame 3: the guard, and the move ends */
    s.state[1] = 0u;
    SAMPLE();                                    /* frame 4 */
    expect("frame data: the connected flag and the guard are one contact",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    /* A defender already in class 7 on the first sample is not a contact. */
    FRESH(0, 0x2a5u);
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: no guard on the first sample after enabling",
        recomp_combo_hud_frame_data(0u)->valid && recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A session that ended in class 7, then a reinstall with the panel still
       on: the install forgets the move, the class and the meter, so the next
       guard still shows. */
    FRESH(0, 0x2a5u);
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    SAMPLE();
    recomp_combo_hud_install();
    expect("frame data: a reinstall forgets the move and the meter",
        !recomp_combo_hud_frame_data(0u)->valid && recomp_frame_meter_length() == 0u);
    s.state[0] = 3u; s.state[1] = 0u; s.started[0] = 1u;
    SAMPLE();
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a reinstall forgets the last class",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD);

    /* The game flags the defender: with no side in an attack class, the other
       side is the attacker. P1's move ends on the contact frame. */
    FRESH(0, 0x2a5u);
    SAMPLE();
    s.state[0] = 0u; s.connected[1] = 1u;
    SAMPLE();
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a flag on the defender credits the side that went idle",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Both sides in an attack class: the flagged side is the defender. */
    FRESH(0, 0x2a5u);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();
    s.connected[1] = 1u;
    SAMPLE();
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();
    expect("frame data: both attacking, the flagged side is the defender",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD);

    /* Defender flagged while attacking, attacker ended on the contact frame:
       the defender flag identifies the attacker, not the other side's class. */
    FRESH(1, 0x2b0u);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 3u;
    s.record[0][0] = 15u; s.record[0][1] = 3u; s.record[0][2] = 21u;
    SAMPLE();
    s.state[1] = 0u; s.connected[0] = 1u;        /* P2 ends as its hitbox connects on attacking P1 */
    SAMPLE();
    s.damage[0] = 12u; s.state[0] = 9u; s.counter[0] = 2u;
    SAMPLE();
    s.state[0] = 0u;
    SAMPLE();
    expect("frame data: defender flag overrides attacking class on contact frame",
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(1u)->advantage == 2 &&
        recomp_combo_hud_frame_data(1u)->counter == RECOMP_FRAME_DATA_COUNTER_CH &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Connected flag one frame before the damage counter rises: the damage rise
       must not drop a move that ended on the contact frame, or delay classification. */
    FRESH(0, 0x2a5u);
    SAMPLE();
    s.state[0] = 0u; s.connected[1] = 1u;        /* P1 ends on the connected frame */
    SAMPLE();
    s.damage[1] = 12u; s.state[1] = 9u;          /* damage rises on the next frame */
    SAMPLE();
    s.state[1] = 0u;
    SAMPLE();
    expect("frame data: connected then damage rise keeps the hit",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == 2);

    FRESH(0, 0x2a5u);
    SAMPLE();
    s.connected[1] = 1u;
    SAMPLE();
    s.damage[1] = 12u; s.state[1] = 10u;         /* launch classified on the damage frame itself */
    SAMPLE();
    expect("frame data: connected then damage rise classifies without delay",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* A connected flag that stays set on the guard frame does not restart the watch. */
    FRESH(0, 0x2a5u);
    SAMPLE();
    s.connected[1] = 1u;
    SAMPLE();
    s.state[0] = 0u; s.connected[1] = 1u; s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a repeated connected flag on the guard frame is one contact",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    /* Every attack class is a move. */
    for (unsigned attack = 3u; attack <= 6u; ++attack) {
        FRESH(0, 0x40u + attack);
        s.state[0] = attack;
        SAMPLE();
        expect("frame data: classes 3 to 6 are attacks",
            recomp_combo_hud_frame_data(0u)->valid && recomp_combo_hud_frame_data(0u)->move == 0x40u + attack);
    }

    /* A class outside the fight (0x10, a reset or intro motion) is idle on the meter, not recovery. */
    FRESH(0, 0x2a5u);
    SAMPLE();
    s.state[0] = 0x10u;
    SAMPLE();
    expect("frame data: a non-fight class is an idle meter phase",
        recomp_frame_meter_length() == 2u && recomp_frame_meter_phase(0u, 1u) == RECOMP_METER_IDLE);

    /* The hitbox met the defender during the move the attacker was in before the
       sample's tracker pass. A move that ended on the guard frame gets the guard; a
       cancel into another move leaves the new move with none. */
    FRESH(1, 0x2b0u);
    SAMPLE();
    s.state[1] = 0u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* the move ends as the guard shows */
    SAMPLE();
    s.state[0] = 0u;
    SAMPLE();
    expect("frame data: a move that ends on the guard frame is credited",
        recomp_combo_hud_frame_data(1u)->move == 0x2b0u && recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(1u)->advantage == 2);

    FRESH(1, 0x2b0u);
    SAMPLE();
    s.started[1] = 1u; s.move[1] = 0x2b1u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* a cancel on the guard frame */
    SAMPLE();
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a cancel on the guard frame does not credit the new move",
        recomp_combo_hud_frame_data(1u)->move == 0x2b1u && recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);

    FRESH(1, 0x2b0u);
    SAMPLE();
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* a same-move-id cancel on the guard frame */
    SAMPLE();
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a same-move cancel on the guard frame does not credit the restarted move",
        recomp_combo_hud_frame_data(1u)->move == 0x2b0u && recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);
#undef FRESH

    /* The hooks read the game's move record and trust no pointer: a record
       outside guest RAM reads as none, and off or online they only call the
       game's own routines (an unmapped table would abort this test). */
    begin(false);
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(false);
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x80000000u | MOVE_TABLE); /* the game's pointers are cached-window ones */
    put_u16(MOVE_TABLE + 5u * 12u, 11u);
    put_u16(MOVE_TABLE + 5u * 12u + 2u, 3u);
    put_u16(MOVE_TABLE + 5u * 12u + 4u, 17u);
    put_u16(FRAME_MOVE_ID, 5u);
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    put_u32(recomp_runtime.registers.esp + 8u, 0u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hook reads the game's record", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->startup == 11u && recomp_combo_hud_frame_data(0u)->active == 3u &&
        recomp_combo_hud_frame_data(0u)->recovery == 17u);
    /* The hit pass reads the game's critical flag and counter level after its own processing. */
    put_u16(FRAME_DAMAGE + FRAME_FIGHTER_STRIDE, 7u);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    counter_level[1] = 1u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    critical[1] = 1u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    critical[1] = 0u;
    counter_level[1] = 0u;
    expect("frame data hook reads the critical flag",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL);
    RecompFrameDataText hooked;
    recomp_combo_hud_frame_data_text(0u, &hooked);
    expect("frame data hook reads the counter level", strcmp(hooked.value, "CR HCH") == 0);
    /* A Live session in between drops what was tracked: its clock stopped. */
    recomp_combo_hud_set_frame_data_online(true);
    recomp_combo_hud_set_frame_data_online(false);
    expect("going online drops the tracked move", recomp_combo_hud_frame_data(0u)->valid == false);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    put_u16(FRAME_MOVE_ID, 0xffffu);                            /* 0xffff * 12 past the table's 0x400 bytes */
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x03fffff0u);          /* and a table at the end of RAM */
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data record past guest RAM reads as none", !recomp_combo_hud_frame_data(0u)->valid);
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0xdeadbeefu);
    recomp_combo_hud_set_frame_data_online(true);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    recomp_combo_hud_set_frame_data_online(false);
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hooks off or online read no record", recomp_combo_hud_frame_data(0u)->valid == false);
#undef CONTACT_AND_HIT
#undef CONTACT
#undef SAMPLE

    if (failures == 0) puts("combo hud tests passed");
    return failures != 0;
}
