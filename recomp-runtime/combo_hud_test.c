/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "combo_hud.h"
#include "frame_data.h"
#include "hit_voice.h"
#include "kernel_abi.h"
#include "runner_assets.h"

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

/* live_session.h: whether a Live fight runs on rollback. */
static bool rollback_active;
bool recomp_live_rollback_active(void) { return rollback_active; }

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
uint32_t recomp_runner_palette(uint32_t *colours)
{
    (void)colours;
    return 0u; /* no runner asset area: the DAMAGE label is never made */
}
void recomp_runner_sprite(unsigned slot, unsigned log_width, unsigned log_height, uint32_t palette)
{
    (void)slot;
    (void)log_width;
    (void)log_height;
    (void)palette;
}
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
    char text[96], value[8];
    int x, y;
    RecompHudTextTone tone;
} PanelRun;
static PanelRun panel_runs[8];
static unsigned panel_run_count;

bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw) { panel_draw = draw; return true; }
void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw) { if (panel_draw == draw) panel_draw = NULL; }
void recomp_hud_text_style(RecompHudTextStyle *style) { memset(style, 0, sizeof *style); style->scale = 0.9f; }
int recomp_hud_text_height(float scale) { (void)scale; return 16; }
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)tone; (void)style;
    return (int)strlen(text) * 7;
}
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)style;
    PanelRun *run = &panel_runs[panel_run_count++];
    snprintf(run->text, sizeof run->text, "%s", text);
    run->value[0] = '\0'; run->x = x; run->y = y; run->tone = tone;
    return true;
}
bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width, RecompHudTextTone tone,
    const RecompHudTextStyle *style)
{
    (void)width; (void)style;
    if (*label == '\0') return false;
    PanelRun *run = &panel_runs[panel_run_count++];
    snprintf(run->text, sizeof run->text, "%s", label);
    snprintf(run->value, sizeof run->value, "%s", value);
    run->x = x; run->y = y; run->tone = tone;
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
    if (panel_draw == NULL) return false;
    panel_draw();
    return true;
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
    begin(false);
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(false);
    RecompFrameDataSample s;
#define SAMPLE() do { recomp_combo_hud_frame_sample(&s); \
    memset(s.started, 0, sizeof s.started); memset(s.connected, 0, sizeof s.connected); } while (0)
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 7u;
    s.record[0][0] = 13u; s.record[0][1] = 2u; s.record[0][2] = 25u;
    SAMPLE();                                    /* frame 1: the move starts */
    SAMPLE();                                    /* frame 2 */
    s.damage[1] = 12u; s.state[1] = 8u;          /* the damage counter rises: a contact */
    SAMPLE();                                    /* frame 3 */
    SAMPLE();                                    /* frame 4: the defender's class says a hit */
    s.state[0] = 0u;                              /* the move ends; the attacker is free */
    SAMPLE();                                    /* frame 5 */
    s.state[1] = 8u;                             /* still in hit stun */
    SAMPLE();                                    /* frame 6 */
    s.state[1] = 0u;                              /* the defender's class changes now */
    SAMPLE();                                    /* frame 7: its free frame is the one before */
    const RecompFrameDataMove *m = recomp_combo_hud_frame_data(0u);
    expect("frame data startup", m != NULL && m->valid && m->move == 0x2a5u && m->startup == 13u);
    expect("frame data active", m != NULL && m->active == 2u);
    expect("frame data recovery", m != NULL && m->recovery == 25u);
    expect("frame data hit advantage", m != NULL && m->outcome == RECOMP_FRAME_DATA_HIT && m->advantage == 1);
    RecompFrameDataText text;
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data hit text", strcmp(text.frames, "P1  Startup 13  Active 2  Recovery 25") == 0 &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "+1") == 0 &&
        text.tone == RECOMP_HUD_TEXT_POSITIVE);
    /* P1's frames and its plus in the game's blue; P2 has no move yet. */
    expect("frame data draws the plus in blue", draw_panel() && panel_run_count == 3u &&
        strcmp(panel_runs[0].text, text.frames) == 0 && panel_runs[0].tone == RECOMP_HUD_TEXT_LABEL &&
        strcmp(panel_runs[1].text, "On Hit") == 0 && strcmp(panel_runs[1].value, "+1") == 0 &&
        panel_runs[1].tone == RECOMP_HUD_TEXT_POSITIVE && panel_runs[1].y == panel_runs[0].y &&
        strcmp(panel_runs[2].text, "P2  No Move Yet") == 0 && panel_runs[2].y > panel_runs[0].y);
    /* The last move's result goes when the next move starts: it shows no
       outcome, never an empty one, until the move connects. */
    s.started[0] = 1u; s.move[0] = 0x2a6u; s.state[0] = 7u;
    s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 12u;
    SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data next move drops the last result", text.outcome[0] == '\0' && text.value[0] == '\0' &&
        strcmp(text.frames, "P1  Startup 9  Active 1  Recovery 12") == 0);

    /* Zero is neutral. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a7u; s.state[0] = 7u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();                                    /* frame 1 */
    s.damage[1] = 7u; s.state[1] = 8u;           /* contact */
    SAMPLE();                                    /* frame 2 */
    SAMPLE();                                    /* frame 3: a hit */
    s.state[0] = 0u;
    SAMPLE();                                    /* frame 4: the attacker is free */
    s.state[1] = 0u;
    SAMPLE();                                    /* frame 5: its free frame is 4 */
    const RecompFrameDataMove *even = recomp_combo_hud_frame_data(0u);
    expect("frame data zero advantage", even != NULL && even->outcome == RECOMP_FRAME_DATA_HIT &&
        even->advantage == 0);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data zero text", strcmp(text.outcome, "On Hit") == 0 &&
        strcmp(text.value, "0") == 0 && text.tone == RECOMP_HUD_TEXT_VALUE);

    /* A guarded hit: no damage, the defender enters its guard-stun class 9,
       and the class change is attributed to the frame before it is seen. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 7u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    SAMPLE();                                    /* frame 2 */
    s.damage[0] = 5u; s.state[0] = 9u;             /* a contact the game never applies damage for: a guard */
    SAMPLE();                                    /* frame 3 */
    s.state[0] = 9u;                             /* guard stun */
    SAMPLE();                                    /* frame 4: a block */
    s.state[0] = 0u;                              /* the guard ends; its free frame is the one before */
    SAMPLE();                                    /* frame 5 */
    s.state[1] = 0u;                              /* the attacker is free */
    SAMPLE();                                    /* frame 6 */
    const RecompFrameDataMove *block = recomp_combo_hud_frame_data(1u);
    expect("frame data block startup", block != NULL && block->startup == 15u);
    expect("frame data block active", block != NULL && block->active == 3u);
    expect("frame data block recovery", block != NULL && block->recovery == 21u);
    expect("frame data block advantage", block != NULL &&
        block->outcome == RECOMP_FRAME_DATA_GUARD && block->advantage == -2);
    recomp_combo_hud_frame_data_text(1u, &text);
    expect("frame data block text", strcmp(text.frames, "P2  Startup 15  Active 3  Recovery 21") == 0 &&
        strcmp(text.outcome, "On Guard") == 0 && strcmp(text.value, "-2") == 0 &&
        text.tone == RECOMP_HUD_TEXT_NEGATIVE);
    expect("frame data draws the minus in red", draw_panel() && panel_run_count == 3u &&
        strcmp(panel_runs[0].text, "P1  No Move Yet") == 0 && strcmp(panel_runs[2].value, "-2") == 0 &&
        panel_runs[2].tone == RECOMP_HUD_TEXT_NEGATIVE && strcmp(panel_runs[2].text, "On Guard") == 0);
    *recomp_memory(BATTLE_MODE, 1u) = 0u;
    panel_run_count = 0u;
    panel_draw();
    expect("frame data draws nothing outside Sparring", panel_run_count == 0u);

    /* Off, and online, the panel follows nothing and draws nothing. */
    recomp_combo_hud_set_frame_data(false);
    expect("frame data off removes the draw callback", panel_draw == NULL);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x321u; s.state[0] = 7u;
    SAMPLE();
    expect("frame data off", recomp_combo_hud_frame_data(0u)->valid == false);
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(true);
    s.started[0] = 1u;
    SAMPLE();
    expect("frame data online outside a rollback fight", recomp_combo_hud_frame_data(0u)->valid == false &&
        draw_panel() && panel_run_count == 0u);
    /* A Live fight on rollback: the panel follows it in its own battle mode,
       under the hold-feedback band. */
    rollback_active = true;
    panel_draw(); /* the fight's first present: it starts clean */
    s.started[0] = 1u; s.record[0][0] = 12u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    *recomp_memory(BATTLE_MODE, 1u) = 4u;
    panel_run_count = 0u;
    panel_draw();
    expect("frame data over a Live fight", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->move == 0x321u && panel_run_count == 2u && panel_runs[0].y == 392);
    /* A rewind puts the tracking back, so the frames run again count once. */
    unsigned char saved[512];
    expect("frame data state fits", recomp_combo_hud_frame_state_size() <= sizeof saved);
    recomp_combo_hud_frame_state_save(saved);
    s.started[0] = 1u; s.move[0] = 0x322u;
    SAMPLE();
    recomp_combo_hud_frame_state_restore(saved);
    expect("frame data rewinds", recomp_combo_hud_frame_data(0u)->move == 0x321u);
    rollback_active = false;
    panel_run_count = 0u;
    panel_draw();
    expect("frame data leaves with the Live fight", panel_run_count == 0u);
    /* Its end is seen at a present, with no hit pass before the next fight. */
    rollback_active = true;
    panel_run_count = 0u;
    panel_draw();
    expect("the next Live fight starts clean", !recomp_combo_hud_frame_data(0u)->valid && panel_run_count == 0u);
    rollback_active = false;
    recomp_combo_hud_set_frame_data_online(false);

    /* A measurement ends without a result when it stops meaning its move's
       frame data: the attacker starting another move before it is free, the
       defender acting for itself, or a contact with no move behind it. Each
       leaves the move's frames on the panel and no outcome. */
#define CONTACT(move_id, defender, defender_class) do { \
        recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true); \
        memset(&s, 0, sizeof s); \
        s.started[0] = 1u; s.move[0] = (move_id); s.state[0] = 3u; \
        s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u; \
        SAMPLE(); \
        s.damage[defender] = 7u; s.state[defender] = (defender_class); \
        SAMPLE(); \
        SAMPLE(); } while (0)
#define CONTACT_AND_HIT(move_id, defender) CONTACT(move_id, defender, 8u)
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
    s.damage[1] = 20u; s.state[1] = 8u; SAMPLE();  /* damage rises with the attacker idle */
    SAMPLE();
    for (unsigned i = 0u; i < 90u; ++i) SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a stray hit after the attacker is free shows no advantage",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == measured);

    /* A contact while a measure is armed and the attacker is idle spoils it. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 0u; SAMPLE();
    s.damage[1] = 30u; s.state[1] = 8u; SAMPLE();  /* struck again before the defender recovers */
    s.state[1] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a second contact with the attacker idle drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* The watch gives up 240 frames after the contact: a stun freed on frame
       240 is measured, one freed a frame later is not. */
    for (unsigned late = 0u; late < 2u; ++late) {
        CONTACT_AND_HIT(0x10u, 1u);                 /* frames 1-3; the contact is frame 2 */
        s.state[0] = 0u; SAMPLE();                  /* frame 4: the attacker is free */
        s.state[1] = 8u;
        for (unsigned frame_no = 5u; frame_no < 242u + late; ++frame_no) SAMPLE();
        s.state[1] = 0u; SAMPLE();                  /* frame 242 or 243 */
        const RecompFrameDataMove *timed = recomp_combo_hud_frame_data(0u);
        if (late == 0u)
            expect("frame data: a stun freed within 240 frames is measured",
                timed->outcome == RECOMP_FRAME_DATA_HIT && timed->advantage == 237);
        else
            expect("frame data: a stun still held after 240 frames is dropped",
                timed->outcome == RECOMP_FRAME_DATA_NONE);
    }

    /* A plain hit is the defender in class 8 for one reaction move; a guard
       that chains onto another reaction (a guard break) or on into a
       knockdown is not an advantage. */
    CONTACT(0x10u, 1u, 8u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a class 8 hit is measured", recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == 0);

    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.move[1] = 0x1eeu; SAMPLE();                    /* the guard stun moves on to another reaction */
    s.state[1] = 12u; SAMPLE();                      /* and a knockdown */
    s.state[1] = 0u; s.move[1] = 0u; SAMPLE();
    expect("frame data: a guard that chains onto another reaction is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 12u; SAMPLE();                      /* a guard thrown into a knockdown */
    s.state[1] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a guard that ends in a knockdown is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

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

    CONTACT(0x10u, 1u, 8u);
    s.state[1] = 8u; SAMPLE();
    s.state[1] = 12u; SAMPLE();                      /* the hit stun ends on the floor */
    s.state[0] = 0u; SAMPLE();
    expect("frame data: a hit stun that ends in a knockdown is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* A critical stun is Cr whatever its class, and is not a number. */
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
    expect("frame data: a critical stun is Cr",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "Cr") == 0);

    /* A guard is never labelled, even when it ends in a throw's class. */
    CONTACT(0x10u, 1u, 9u);
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 10u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a guard that ends thrown is not a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A hit chain that moves on to another reaction move is still dropped. */
    CONTACT(0x10u, 1u, 8u);
    s.move[1] = 0x1eeu; s.state[1] = 8u; SAMPLE();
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
    /* The hit pass reads the game's critical flag after its own processing. */
    put_u16(FRAME_DAMAGE + FRAME_FIGHTER_STRIDE, 7u);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    critical[1] = 1u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    critical[1] = 0u;
    expect("frame data hook reads the critical flag",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL);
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

    /* Direct frame_data.h module entry points match combo_hud's forwarding. */
    expect("frame data lookup exposes move_start and hit_pass",
        recomp_frame_data_lookup_manual(MOVE_START) != NULL &&
        recomp_frame_data_lookup_manual(HIT_PASS) != NULL &&
        recomp_frame_data_lookup_manual(ATTACK_DAMAGE) == NULL &&
        recomp_combo_hud_lookup_manual(MOVE_START) == recomp_frame_data_lookup_manual(MOVE_START) &&
        recomp_combo_hud_lookup_manual(HIT_PASS) == recomp_frame_data_lookup_manual(HIT_PASS));
    recomp_frame_data_install();
    recomp_frame_data_set_enabled(true);
    recomp_frame_data_set_online(false);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x55u; s.state[0] = 3u;
    s.record[0][0] = 12u; s.record[0][1] = 2u; s.record[0][2] = 19u;
    recomp_frame_data_sample(&s);
    expect("direct frame_data_move matches", recomp_frame_data_move(0u) != NULL &&
        recomp_frame_data_move(0u)->valid && recomp_frame_data_move(0u)->move == 0x55u &&
        recomp_frame_data_move(0u)->startup == 12u && recomp_frame_data_move(2u) == NULL);
    recomp_frame_data_text(0u, &text);
    expect("direct frame_data_text matches",
        strcmp(text.frames, "P1  Startup 12  Active 2  Recovery 19") == 0);
    recomp_frame_data_set_enabled(false);

    /* Unified life bar colour table: names and RGB stay paired in one table. */
    const RecompLifeBarColour *colours = recomp_life_bar_colours();
    expect("life bar default entry", strcmp(colours[RECOMP_LIFE_BAR_DEFAULT].name, "default") == 0 &&
        colours[RECOMP_LIFE_BAR_DEFAULT].rgb == 0u);
    expect("life bar custom entry", strcmp(colours[RECOMP_LIFE_BAR_CUSTOM].name, "custom") == 0 &&
        colours[RECOMP_LIFE_BAR_CUSTOM].rgb == 0u);
    expect("life bar blue entry", strcmp(colours[10].name, "blue") == 0 && colours[10].rgb == 0x2e62ffu);
    bool colours_ok = true;
    for (unsigned i = 1u; i < RECOMP_LIFE_BAR_CUSTOM; ++i)
        if (colours[i].name == NULL || colours[i].name[0] == '\0' || colours[i].rgb == 0u) colours_ok = false;
    expect("life bar palette entries all have name and rgb", colours_ok);
#undef CONTACT_AND_HIT
#undef CONTACT
#undef SAMPLE

    if (failures == 0) puts("combo hud tests passed");
    return failures != 0;
}
