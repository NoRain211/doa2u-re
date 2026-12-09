/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "combo_hud.h"
#include "frame_data.h"
#include "frame_meter.h"
#include "hit_voice.h"
#include "input_host_win32.h"
#include "kernel_abi.h"
#include "overlay_hud.h"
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
    MAX_LIFE = 0x0087d498u,
    CRITICAL = 0x00df38c0u,
    CRITICAL_TAKEN = 0x00df38d8u,
    CRITICAL_ALLOWS = 0x00df3c70u,
    SPRITE_FLIP = 0x008a09a0u,
    TEXTURE_PAGES = 0x0067ce78u,
    DIGIT_SPRITE = 0x100a7u,
    LIFE_SPRITE = 0x1001cu,
    DRAIN_SPRITE = 0x1001du,
    PAGES = 0x00600000u,             /* life bar page entries, palettes and colours */
    LINE = 22u,
    ROW = 0x58u,
    STACK = 0x00100000u,
    ATTACK_DAMAGE = 0x001159f0u,
    POPUPS_FIRST = 0x000b8ae0u,
    POPUPS_LAST = 0x000b8810u,
    SPRITE_DRAW = 0x000b11e0u,
    SPRITE = 0x00075a50u,
    MOVE_START = 0x0010cce0u,
    HIT_PASS = 0x00107170u,
    FIGHT_RESET = 0x001112e0u,
    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_PAIRED = 0x0087ae66u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_NEW_MOTION = 0x0087ae70u,
    FRAME_HIT_OVERLAP = 0x0087ae72u,
    FRAME_ACTIONABLE = 0x0087ae7cu,
    FRAME_FIGHTER_STRIDE = 0x94u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_SECTIONS = 0x008a3cf8u,
    GAME_MODE_STATE = 0x008a56d0u,
    BATTLE_STATE = 0x00878394u,
    TASKS_SUSPENDED = 0x008783c9u,
    PAUSE_MENU_OPEN = 0x0087ae02u,
    SPARRING_MENU_OPEN = 0x00eb8672u,
    MOVE_TABLE = 0x00500000u,
    MOVE_TABLE_P2 = 0x00510000u,
    SEC0_TABLE = 0x00520000u,
    SEC0_TABLE_P2 = 0x00530000u,
    SEC2_TABLE = 0x00540000u,
    SEC2_TABLE_P2 = 0x00550000u,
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
static uint8_t game[0x2800]; /* 0x87ae00: mode, life, pause flag, fighter state */
static uint8_t phase[0x80];  /* 0x878380: battle state (0x878394), tasks suspended (0x8783c9) */
static uint8_t hud[0x2600];  /* 0x8a0980: origin, counter, HUD y */
static uint8_t mode_state[4]; /* 0x8a56d0: game mode state (5 = active match) */
static uint8_t sparring_ui[4]; /* 0xeb8670: Sparring menu open (0xeb8672) */
static uint8_t scale[4];     /* 0x415994: the counter's 0.88 */
static uint8_t textures[0x20]; /* 0x67ce78: texture page group pointers */
static uint8_t combo[0x10];  /* 0xdf4a00: the combo's damage */
static uint8_t critical[0x20]; /* 0xdf38c0: critical stun flags (+0) and damage taken (+0x18) */
static uint8_t counter_level[2]; /* 0xdf3c30: the counter level of the hit each side took */
static uint8_t critical_allows[4]; /* 0xdf3c70: critical stun damage allowed */
static uint8_t facing_away[4];     /* 0xdf38b0: back-turned flag per side */
static uint8_t sparring_info[0x30]; /* 0x8a61c0: move damage (+0xc) and revision scale (+0x10), 0x14 stride */
static uint8_t stack[0x200];
static uint8_t pages[0x2000];
static uint8_t sections[0x210];  /* 0x8a3cf8: 4 character banks x 0x21 x 4 */
static uint8_t moves[0x3000];    /* 0x500000: bank 0 move records */
static uint8_t moves_p2[0x3000]; /* 0x510000: bank 1 move records */
static uint8_t sec0[0x2000];     /* 0x520000: bank 0 section 0 motion records */
static uint8_t sec0_p2[0x2000];  /* 0x530000: bank 1 section 0 motion records */
static uint8_t sec2[0x2400];     /* 0x540000: bank 0 section 2 hit records */
static uint8_t sec2_p2[0x2400];  /* 0x550000: bank 1 section 2 hit records */

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if ((address & 0xfc000000u) == 0x80000000u) address &= 0x03ffffffu; /* the cached window */
    if (address >= STACK && address + width <= STACK + sizeof stack) return stack + (address - STACK);
    if (address >= 0x00878380u && address + width <= 0x00878380u + sizeof phase)
        return phase + (address - 0x00878380u);
    if (address >= 0x0087ae00u && address + width <= 0x0087ae00u + sizeof game)
        return game + (address - 0x0087ae00u);
    if (address >= 0x008a0980u && address + width <= 0x008a0980u + sizeof hud)
        return hud + (address - 0x008a0980u);
    if (address >= GAME_MODE_STATE && address + width <= GAME_MODE_STATE + sizeof mode_state)
        return mode_state + (address - GAME_MODE_STATE);
    if (address >= 0x00eb8670u && address + width <= 0x00eb8670u + sizeof sparring_ui)
        return sparring_ui + (address - 0x00eb8670u);
    if (address >= 0x00415994u && address + width <= 0x00415994u + sizeof scale)
        return scale + (address - 0x00415994u);
    if (address >= PAGES && address + width <= PAGES + sizeof pages) return pages + (address - PAGES);
    if (address >= TEXTURE_PAGES && address + width <= TEXTURE_PAGES + sizeof textures)
        return textures + (address - TEXTURE_PAGES);
    if (address >= FRAME_SECTIONS && address + width <= FRAME_SECTIONS + sizeof sections)
        return sections + (address - FRAME_SECTIONS);
    if (address >= MOVE_TABLE && address + width <= MOVE_TABLE + sizeof moves)
        return moves + (address - MOVE_TABLE);
    if (address >= MOVE_TABLE_P2 && address + width <= MOVE_TABLE_P2 + sizeof moves_p2)
        return moves_p2 + (address - MOVE_TABLE_P2);
    if (address >= SEC0_TABLE && address + width <= SEC0_TABLE + sizeof sec0)
        return sec0 + (address - SEC0_TABLE);
    if (address >= SEC0_TABLE_P2 && address + width <= SEC0_TABLE_P2 + sizeof sec0_p2)
        return sec0_p2 + (address - SEC0_TABLE_P2);
    if (address >= SEC2_TABLE && address + width <= SEC2_TABLE + sizeof sec2)
        return sec2 + (address - SEC2_TABLE);
    if (address >= SEC2_TABLE_P2 && address + width <= SEC2_TABLE_P2 + sizeof sec2_p2)
        return sec2_p2 + (address - SEC2_TABLE_P2);
    if (address >= 0x008a61c0u && address + width <= 0x008a61c0u + sizeof sparring_info)
        return sparring_info + (address - 0x008a61c0u);
    if (address >= 0x00df38b0u && address + width <= 0x00df38b0u + sizeof facing_away)
        return facing_away + (address - 0x00df38b0u);
    if (address >= CRITICAL && address + width <= CRITICAL + sizeof critical)
        return critical + (address - CRITICAL);
    if (address >= 0x00df3c30u && address + width <= 0x00df3c30u + sizeof counter_level)
        return counter_level + (address - 0x00df3c30u);
    if (address >= CRITICAL_ALLOWS && address + width <= CRITICAL_ALLOWS + sizeof critical_allows)
        return critical_allows + (address - CRITICAL_ALLOWS);
    if (address >= 0x00df4a00u && address + width <= 0x00df4a00u + sizeof combo)
        return combo + (address - 0x00df4a00u);
    fprintf(stderr, "unexpected guest access %08x\n", address);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

static void put_u32_early(uint32_t address, uint32_t value) { memcpy(recomp_memory(address, 4u), &value, 4u); }

/* ---- Guest routines the HUD calls ------------------------------------- */

static unsigned attack_defender, attack_amount;

/* As 0x1159f0: the attack routine adds its damage to the defender's pending
   damage (life record + 2), which 0x119420 then lands. */
void sub_001159F0(void)
{
    uint16_t *pending = recomp_memory_u16(LIFE + SIDE_STRIDE * attack_defender + 2u);
    *pending = (uint16_t)(*pending + attack_amount);
}

typedef struct LifeBarDraw {
    uint32_t sprite;
    uint8_t slot;
    float width;
    uint32_t colour;
} LifeBarDraw;
static LifeBarDraw life_draws[8];
static unsigned life_draw_count;

void sub_000B8AE0(void) {}
void sub_000B8810(void) {}
void sub_000B11E0(void)
{
    const uint32_t record = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    if (record == 0u || life_draw_count >= sizeof life_draws / sizeof life_draws[0]) return;
    LifeBarDraw *draw = &life_draws[life_draw_count++];
    draw->sprite = *recomp_memory_u32(record + 4u);
    draw->slot = *recomp_memory(record + 0x10u, 1u);
    memcpy(&draw->width, recomp_memory(record + 0x14u, 4u), 4u);
    draw->colour = *recomp_memory_u32(record + 0x1cu);
}
void sub_0010CCE0(void) {}
void sub_00107170(void) {}
void sub_001112E0(void) {}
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
static bool runner_area; /* the frame meter's bars need one; the DAMAGE label tests do not have it */
static unsigned page_palettes; /* life bar test: palettes made in pages */
uint32_t recomp_runner_palette(uint32_t *colours)
{
    if (page_palettes > 0u && page_palettes < 3u) {
        const uint32_t header = PAGES + 0x800u * ++page_palettes;
        *colours = header + 0x400u;
        return header;
    }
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
    if (locked_address < PAGES || locked_address >= PAGES + sizeof pages) return false;
    *cpu_address = locked_address;
    return true;
}

/* Group 1's pages at PAGES: the life fill (page 2) and the drain bar (page 3)
   bound to one game palette whose colours are pure red. */
static void life_pages(void)
{
    memset(pages, 0, sizeof pages);
    put_u32_early(TEXTURE_PAGES + 4u, PAGES);
    put_u32_early(PAGES + 8u * 2u + 4u, PAGES + 0x100u);
    put_u32_early(PAGES + 8u * 3u + 4u, PAGES + 0x100u);
    put_u32_early(PAGES + 0x100u, 0x00830001u);
    put_u32_early(PAGES + 0x104u, PAGES + 0x400u);
    for (unsigned i = 0u; i < 256u; ++i) put_u32_early(PAGES + 0x400u + 4u * i, 0xff000000u | (i << 16));
    page_palettes = 1u;
}

/* The colour index 255 of the palette a page of group 1 binds, as 0xRRGGBB. */
static uint32_t page_colour(unsigned page)
{
    const uint32_t palette = *recomp_memory_u32(PAGES + 8u * page + 4u);
    return *recomp_memory_u32(*recomp_memory_u32(palette + 4u) + 4u * 255u) & 0xffffffu;
}

static void draw_bar(uint32_t record, uint32_t sprite)
{
    put_u32_early(record + 4u, sprite);
    put_u32_early(recomp_runtime.registers.esp + 4u, record);
    recomp_combo_hud_lookup_manual(SPRITE_DRAW)();
}

/* The frame data panel publishes a structured DOA6 Skill Info + Frame Meter
   snapshot via overlay_hud.c from its registered HUD callback. */
static RecompHudTextDrawFn panel_draw;
static RecompOverlayFrameData panel_snap;
static bool host_keys[RECOMP_INPUT_HOST_KEY_COUNT];
static bool host_keys_bound[RECOMP_INPUT_HOST_KEY_COUNT];
bool recomp_input_host_key(RecompInputHostKey key)
{
    return (unsigned)key < RECOMP_INPUT_HOST_KEY_COUNT ? host_keys[key] : false;
}
bool recomp_input_host_key_bound(RecompInputHostKey key)
{
    return (unsigned)key < RECOMP_INPUT_HOST_KEY_COUNT ? host_keys_bound[key] : false;
}
bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw) { panel_draw = draw; return true; }
void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw) { if (panel_draw == draw) panel_draw = NULL; }
void recomp_hud_text_style(RecompHudTextStyle *style) { memset(style, 0, sizeof *style); style->scale = 0.9f; }
int recomp_hud_text_height(float scale) { (void)scale; return 16; }
bool recomp_hud_sprite_draw(uint32_t sprite_id, int x, int y) { (void)sprite_id; (void)x; (void)y; return true; }
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)tone; (void)style;
    return (text == NULL || *text == '\0') ? -1 : (int)strlen(text) * 7;
}
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)text; (void)x; (void)y; (void)tone; (void)style;
    return true;
}
bool recomp_hud_text_row(const char *label, const char *value, int x, int y, int width, RecompHudTextTone tone,
    const RecompHudTextStyle *style)
{
    (void)label; (void)value; (void)x; (void)y; (void)width; (void)tone; (void)style;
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

static void set_sparring_fight(void)
{
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    *recomp_memory(GAME_MODE_STATE, 1u) = 5u;
    *recomp_memory(BATTLE_STATE, 1u) = 2u;
    *recomp_memory(TASKS_SUSPENDED, 1u) = 0u;
    *recomp_memory(PAUSE_MENU_OPEN, 1u) = 0u;
    *recomp_memory(SPARRING_MENU_OPEN, 1u) = 0u;
}

static void begin(bool online)
{
    memset(game, 0, sizeof game);
    memset(phase, 0, sizeof phase);
    memset(hud, 0, sizeof hud);
    memset(mode_state, 0, sizeof mode_state);
    memset(sparring_ui, 0, sizeof sparring_ui);
    memset(combo, 0, sizeof combo);
    memset(stack, 0, sizeof stack);
    memset(sections, 0, sizeof sections);
    memset(moves, 0, sizeof moves);
    memset(moves_p2, 0, sizeof moves_p2);
    memset(sec0, 0, sizeof sec0);
    memset(sec0_p2, 0, sizeof sec0_p2);
    memset(sec2, 0, sizeof sec2);
    memset(sec2_p2, 0, sizeof sec2_p2);
    memset(critical, 0, sizeof critical);
    memset(counter_level, 0, sizeof counter_level);
    memset(critical_allows, 0, sizeof critical_allows);
    memset(facing_away, 0, sizeof facing_away);
    memset(sparring_info, 0, sizeof sparring_info);
    memset(host_keys, 0, sizeof host_keys);
    memset(host_keys_bound, 0, sizeof host_keys_bound);
    recomp_overlay_hud_set_hidden(false);
    recomp_runtime.registers.esp = STACK + sizeof stack - 0x10u;
    recomp_runtime.registers.eax = 0u;
    recomp_combo_hud_install();
    recomp_combo_hud_set_enabled(!online); /* the runner turns it off online */
}

/* Runs the panel draw callback once and copies the published Frame Data snapshot. */
static void present_panel(void)
{
    RecompOverlayHudSnapshot hud;
    if (panel_draw != NULL) panel_draw();
    recomp_overlay_hud_take_all(&hud);
    panel_snap = hud.frame_data;
}

/* One presented frame of the panel in an active Sparring fight; false with no callback. */
static bool draw_panel(void)
{
    set_sparring_fight();
    memset(&panel_snap, 0, sizeof panel_snap);
    if (panel_draw == NULL) return false;
    present_panel();
    return true;
}

static bool panel_drew_meter(void)
{
    return panel_snap.visible && panel_snap.meter.visible && panel_snap.meter.length > 0u;
}

static int meter_advantage(void)
{
    return panel_snap.meter.summary_valid && panel_snap.meter.has_advantage ? panel_snap.meter.advantage : INT_MIN;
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

    /* Damage the game counts no hits for while the defender is still down (a
       wall after the hit, a throw's later hits, a tumble) adds to the line. */
    begin(false);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    hit(1u, 30u);
    frame();
    hit(1u, 10u);
    frame();
    expect("a wall hit adds to the hit that sent the defender there",
        digit_at(48u, ROW) == 4 && digit_at(67u, ROW) == 0 && digit_draws() == 2u);
    for (unsigned i = 0u; i < 3u; ++i) {
        hit(1u, 1u);
        frame();
    }
    expect("each step of a tumble adds one", digit_at(48u, ROW) == 4 && digit_draws() == 2u &&
        digit_at(67u, ROW) == 3);
    /* Back on its feet, the defender's next hit starts a new line. */
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 0u;
    frame();
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    hit(1u, 7u);
    frame();
    expect("a defender who recovered starts a new line", digit_at(48u, ROW) == 7 && digit_draws() == 1u);

    /* A defender who attacks out of a knockdown (a wake-up kick, class 3-7)
       was never free, but its exchange ended too. */
    begin(false);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 12u;
    hit(1u, 30u);
    frame();
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 5u;
    frame();
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    hit(1u, 7u);
    frame();
    expect("a counter on a wake-up attack starts a new line", digit_at(48u, ROW) == 7 && digit_draws() == 1u);

    /* A line that ran out does not come back with its total: a defender
       still down when the next hit lands starts a new one. */
    begin(false);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 12u;
    hit(1u, 30u);
    for (unsigned i = 0u; i < 65u; ++i) frame(); /* its own frame and 64 more */
    expect("the line ran out", digit_draws() == 0u);
    hit(1u, 7u);
    frame();
    expect("a hit after the line ran out starts a new one", digit_at(48u, ROW) == 7 && digit_draws() == 1u);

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

    /* Critical stun threshold segment: drawn on the active fighter's life bar
       (record + 0x10 == 1), never copied onto the inactive Tag partner's bar
       (record + 0x10 == 2). */
    begin(false);
    memset(textures, 0, sizeof textures);
    memset(critical, 0, sizeof critical);
    memset(critical_allows, 0, sizeof critical_allows);
    critical[1] = 1u;
    put_u16(CRITICAL_ALLOWS + 2u, 60u);
    put_u16(CRITICAL_TAKEN + 2u, 20u);
    put_u16(MAX_LIFE + 2u, 240u);
    *recomp_memory(SPRITE_FLIP, 1u) = 0xffu; /* side 1 */
    const uint32_t bar_record = STACK + 0x40u;
    const float bar_fill = 20.0f;
    put_u32(bar_record + 4u, LIFE_SPRITE);
    memcpy(recomp_memory(bar_record + 0x14u, 4u), &bar_fill, 4u);
    put_u32(bar_record + 0x1cu, 0xffffffffu);
    put_u32(recomp_runtime.registers.esp + 4u, bar_record);

    *recomp_memory(bar_record + 0x10u, 1u) = 1u; /* active fighter */
    life_draw_count = 0u;
    recomp_combo_hud_lookup_manual(SPRITE_DRAW)();
    expect("active life bar draws critical stun segment", life_draw_count == 2u &&
        life_draws[0].sprite == LIFE_SPRITE && life_draws[0].colour == 0xffffffffu &&
        life_draws[1].sprite == LIFE_SPRITE && life_draws[1].colour == 0x60000000u &&
        life_draws[1].width > 5.0f && life_draws[1].width < 6.0f);

    *recomp_memory(bar_record + 0x10u, 1u) = 2u; /* inactive Tag partner */
    life_draw_count = 0u;
    recomp_combo_hud_lookup_manual(SPRITE_DRAW)();
    expect("inactive Tag partner bar skips critical stun segment", life_draw_count == 1u &&
        life_draws[0].sprite == LIFE_SPRITE && life_draws[0].colour == 0xffffffffu);

    *recomp_memory(SPRITE_FLIP, 1u) = 1u; /* side 0: not in critical stun */
    *recomp_memory(bar_record + 0x10u, 1u) = 1u;
    life_draw_count = 0u;
    recomp_combo_hud_lookup_manual(SPRITE_DRAW)();
    expect("non-stunned side draws no critical stun segment", life_draw_count == 1u);

    /* The drain bar (0x1001d, page 3) keeps the game's red under Default and
       non-reddish colours, and turns gold under a reddish fill. */
    life_pages();
    recomp_combo_hud_set_life_bar_colour(RECOMP_LIFE_BAR_DEFAULT, 0u);
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("default keeps the game's fill and drain", page_colour(2u) == 0xff0000u && page_colour(3u) == 0xff0000u);
    recomp_combo_hud_set_life_bar_colour(10u, 0u); /* blue */
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("blue colours the fill, keeps the red drain", page_colour(2u) == 0x2e62ffu && page_colour(3u) == 0xff0000u);
    recomp_combo_hud_set_life_bar_colour(6u, 0u); /* green */
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("green keeps the red drain", page_colour(2u) == 0x2ee05au && page_colour(3u) == 0xff0000u);
    recomp_combo_hud_set_life_bar_colour(1u, 0u); /* red */
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("red turns the drain gold", page_colour(2u) == 0xff2a2au && page_colour(3u) == 0xffc21eu);
    recomp_combo_hud_set_life_bar_colour(RECOMP_LIFE_BAR_CUSTOM, 0x901010u);
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("a reddish custom colour turns the drain gold", page_colour(2u) == 0x901010u &&
        page_colour(3u) == 0xffc21eu);
    recomp_combo_hud_set_life_bar_colour(RECOMP_LIFE_BAR_CUSTOM, 0xff8a1eu);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("an orange custom colour puts the red drain back", page_colour(3u) == 0xff0000u);
    recomp_combo_hud_set_life_bar_colour(1u, 0u);
    draw_bar(bar_record, DRAIN_SPRITE);
    put_u32_early(PAGES + 8u * 3u + 4u, PAGES + 0x100u); /* a rollback restores the game's palette */
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("a rollback gets the gold drain back", page_colour(3u) == 0xffc21eu);
    recomp_combo_hud_set_life_bar_colour(RECOMP_LIFE_BAR_DEFAULT, 0u);
    draw_bar(bar_record, LIFE_SPRITE);
    draw_bar(bar_record, DRAIN_SPRITE);
    expect("default puts both game palettes back", *recomp_memory_u32(PAGES + 8u * 2u + 4u) == PAGES + 0x100u &&
        *recomp_memory_u32(PAGES + 8u * 3u + 4u) == PAGES + 0x100u);
    page_palettes = 0u;
    memset(textures, 0, sizeof textures);

    /* Frame data: the move's frames are the game's own per-move record, and
       the advantage comes from the live actionable/free frames on the same
       frame_clock (attacker class -> 0/1, defender 0x87ae7c -> 1 or class -> 0/1). */
    runner_area = true;
    begin(false);
    runner_area = false;
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(false);
    RecompFrameDataSample s;
#define SAMPLE() do { recomp_combo_hud_frame_sample(&s); \
    memset(s.started, 0, sizeof s.started); memset(s.new_motion, 0, sizeof s.new_motion); \
    memset(s.hit_overlap, 0, sizeof s.hit_overlap); } while (0)
    /* Normal hit (class 9, move < 0xee): attacker free on frame 5, defender
       actionable on frame 6 (while still in class 9 visual tail) -> +1. */
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 3u;
    s.record[0][0] = 13u; s.record[0][1] = 2u; s.record[0][2] = 25u;
    SAMPLE();                                    /* frame 1: the strike starts */
    SAMPLE();                                    /* frame 2 */
    s.hit_overlap[0] = 1u;
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x1eu;
    s.actionable[1] = 1u;                        /* stale actionable from a prior stun: ignored on impact */
    SAMPLE();                                    /* frame 3: normal hit connects */
    s.actionable[1] = 0u;                        /* motion_script_start cleared it */
    SAMPLE();                                    /* frame 4: both still locked */
    s.state[0] = 0u;                             /* frame 5: attacker is free */
    SAMPLE();
    s.actionable[1] = 1u;                        /* frame 6: defender stun ends while still in class 9 tail */
    SAMPLE();
    for (unsigned i = 0u; i < 8u; ++i) SAMPLE(); /* extra visual tail frames must not inflate advantage */
    s.state[1] = 0u; s.actionable[1] = 0u;
    SAMPLE();
    const RecompFrameDataMove *m = recomp_combo_hud_frame_data(0u);
    expect("frame data startup", m != NULL && m->valid && m->move == 0x2a5u && m->startup == 13u);
    expect("frame data active", m != NULL && m->active == 2u);
    expect("frame data recovery", m != NULL && m->recovery == 25u);
    expect("frame data hit advantage", m != NULL && m->outcome == RECOMP_FRAME_DATA_HIT && m->advantage == 1);
    RecompFrameDataText text;
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data hit text", strcmp(text.frames, "P1  Str 13  Act 2  Rcv 25") == 0 &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "+1") == 0 &&
        text.tone == RECOMP_HUD_TEXT_POSITIVE);
    /* P1's frames and plus advantage, P2 empty, plus the offline frame meter. */
    expect("frame data publishes DOA6 snapshot with plus advantage and meter",
        draw_panel() && panel_drew_meter() &&
        panel_snap.side[0].valid && panel_snap.side[0].startup == 13u &&
        panel_snap.side[0].active == 2u && panel_snap.side[0].recovery == 25u &&
        panel_snap.side[0].outcome == RECOMP_FRAME_DATA_HIT && panel_snap.side[0].advantage == 1 &&
        !panel_snap.side[1].valid && meter_advantage() == 1);
    /* The last move's result goes when the next move starts: it shows no
       outcome, never an empty one, until the move connects. */
    s.started[0] = 1u; s.move[0] = 0x2a6u; s.state[0] = 3u;
    s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 12u;
    SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data next move drops the last result", text.outcome[0] == '\0' && text.value[0] == '\0' &&
        strcmp(text.frames, "P1  Str 9  Act 1  Rcv 12") == 0);

    /* Same-frame recovery for attacker and defender is exactly 0 (no off-by-one). */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a7u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();                                    /* frame 1 */
    s.hit_overlap[0] = 1u;
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x1eu;
    SAMPLE();                                    /* frame 2: impact */
    SAMPLE();                                    /* frame 3: both locked */
    s.state[0] = 0u; s.actionable[1] = 1u;       /* frame 4: both free on the exact same frame */
    SAMPLE();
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
    s.hit_overlap[1] = 1u;                       /* overlap; the defender stays idle */
    SAMPLE();                                    /* frame 2 */
    SAMPLE();                                    /* frame 3: no reaction */
    s.state[1] = 0u;
    SAMPLE();                                    /* frame 4 */
    const RecompFrameDataMove *whiff = recomp_combo_hud_frame_data(1u);
    expect("frame data: a contact with no reaction shows no result",
        whiff != NULL && whiff->startup == 15u && whiff->outcome == RECOMP_FRAME_DATA_NONE);

    /* A guarded hit (class 7): defender enters guard stun without overwriting
       its own row as an attack, and advantage is measured from actionable.
       Defender mashing an attack on its first actionable frame still measures. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x04u;
    s.record[0][0] = 99u; s.record[0][1] = 99u; s.record[0][2] = 99u; /* guard must not track on P1 */
    SAMPLE();                                    /* frame 2: guarded */
    SAMPLE();                                    /* frame 3: guard stun */
    s.actionable[0] = 1u;                        /* frame 4: defender actionable (-2 before attacker) */
    SAMPLE();
    s.state[0] = 3u; s.move[0] = 0x05u; s.actionable[0] = 0u; /* frame 5: defender mashes out */
    s.record[0][0] = 0u; s.record[0][1] = 0u; s.record[0][2] = 0u;
    SAMPLE();
    s.state[1] = 0u;                             /* frame 6: attacker is free */
    SAMPLE();
    const RecompFrameDataMove *block = recomp_combo_hud_frame_data(1u);
    expect("frame data guard does not track defender", !recomp_combo_hud_frame_data(0u)->valid);
    expect("frame data block startup", block != NULL && block->startup == 15u);
    expect("frame data block active", block != NULL && block->active == 3u);
    expect("frame data block recovery", block != NULL && block->recovery == 21u);
    expect("frame data block advantage", block != NULL &&
        block->outcome == RECOMP_FRAME_DATA_GUARD && block->advantage == -2);
    recomp_combo_hud_frame_data_text(1u, &text);
    expect("frame data guard text", strcmp(text.frames, "P2  Str 15  Act 3  Rcv 21") == 0 &&
        strcmp(text.outcome, "On Guard") == 0 && strcmp(text.value, "-2") == 0 &&
        text.tone == RECOMP_HUD_TEXT_NEGATIVE);
    expect("frame data publishes guard minus", draw_panel() && panel_drew_meter() &&
        !panel_snap.side[0].valid && panel_snap.side[1].valid &&
        panel_snap.side[1].outcome == RECOMP_FRAME_DATA_GUARD && panel_snap.side[1].advantage == -2 &&
        meter_advantage() == -2);

    /* The same move, hitting: the defender enters class 9 (< 0xee) and the
       result is a number on hit, never a guard (P2's attacker, a minus of 1). */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    s.record[1][0] = 15u; s.record[1][1] = 3u; s.record[1][2] = 21u;
    SAMPLE();                                    /* frame 1 */
    SAMPLE();                                    /* frame 2 */
    s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 9u; s.move[0] = 0x1eu;
    SAMPLE();                                    /* frame 3: hit */
    SAMPLE();                                    /* frame 4 */
    s.state[0] = 0u;                             /* frame 5: defender free (-1 before attacker) */
    SAMPLE();
    s.state[1] = 0u;                             /* frame 6: attacker free */
    SAMPLE();
    const RecompFrameDataMove *hit_minus = recomp_combo_hud_frame_data(1u);
    expect("frame data class 9 hit advantage", hit_minus != NULL &&
        hit_minus->outcome == RECOMP_FRAME_DATA_HIT && hit_minus->advantage == -1);
    recomp_combo_hud_frame_data_text(1u, &text);
    expect("frame data class 9 hit text", strcmp(text.frames, "P2  Str 15  Act 3  Rcv 21") == 0 &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "-1") == 0 &&
        text.tone == RECOMP_HUD_TEXT_NEGATIVE);
    expect("frame data publishes hit minus", draw_panel() && panel_drew_meter() &&
        !panel_snap.side[0].valid && panel_snap.side[1].valid &&
        panel_snap.side[1].outcome == RECOMP_FRAME_DATA_HIT && panel_snap.side[1].advantage == -1 &&
        meter_advantage() == -1);

    /* Visibility gating: pause menu, Sparring menu, suspended tasks, non-fight
       battle state, or leaving Sparring/Training hide (or reset) the panel. */
    *recomp_memory(PAUSE_MENU_OPEN, 1u) = 1u;
    present_panel();
    expect("frame data hides on pause menu", !panel_snap.visible && recomp_combo_hud_frame_data(1u)->valid);
    *recomp_memory(PAUSE_MENU_OPEN, 1u) = 0u;
    *recomp_memory(SPARRING_MENU_OPEN, 1u) = 1u;
    present_panel();
    expect("frame data hides on Sparring menu", !panel_snap.visible && recomp_combo_hud_frame_data(1u)->valid);
    *recomp_memory(SPARRING_MENU_OPEN, 1u) = 0u;
    *recomp_memory(TASKS_SUSPENDED, 1u) = 1u;
    present_panel();
    expect("frame data hides when tasks are suspended", !panel_snap.visible && recomp_combo_hud_frame_data(1u)->valid);
    *recomp_memory(TASKS_SUSPENDED, 1u) = 0u;
    *recomp_memory(BATTLE_STATE, 1u) = 1u;
    present_panel();
    expect("frame data hides outside active fighting", !panel_snap.visible && recomp_combo_hud_frame_data(1u)->valid);
    *recomp_memory(BATTLE_STATE, 1u) = 2u;
    *recomp_memory(BATTLE_MODE, 1u) = 10u; /* Training mode */
    present_panel();
    expect("frame data draws in Training mode", panel_drew_meter() && recomp_combo_hud_frame_data(1u)->valid);
    *recomp_memory(BATTLE_MODE, 1u) = 0u; /* Versus: outside Sparring/Training */
    present_panel();
    expect("frame data draws nothing outside Sparring", !panel_snap.visible &&
        !recomp_combo_hud_frame_data(1u)->valid && recomp_frame_meter_length() == 0u);
    /* Outside modes 9 and 10 the meter resets and does not record stale exchanges. */
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x2a5u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    expect("frame meter does not record outside Sparring", recomp_frame_meter_length() == 0u);
    /* Re-populate and verify leaving match (GAME_MODE_STATE != 5) resets too. */
    set_sparring_fight();
    s.started[1] = 1u; s.move[1] = 0x2b0u; s.state[1] = 3u;
    SAMPLE();
    *recomp_memory(GAME_MODE_STATE, 1u) = 4u; /* left match for frontend / char select */
    present_panel();
    expect("frame data resets when leaving match", !panel_snap.visible && !recomp_combo_hud_frame_data(1u)->valid &&
        recomp_frame_meter_length() == 0u);

    /* Moving/jumping strike (class 2) and down attack (class 14) are tracked. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x120u; s.state[0] = 2u;
    s.record[0][0] = 14u; s.record[0][1] = 4u; s.record[0][2] = 19u;
    SAMPLE();
    s.hit_overlap[0] = 1u;
    s.new_motion[1] = 1u; s.state[1] = 7u; s.move[1] = 0x05u;
    SAMPLE();
    s.state[0] = 0u;
    SAMPLE();
    s.actionable[1] = 1u;
    SAMPLE();
    expect("frame data tracks class 2 moving attacks", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->move == 0x120u &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x130u; s.state[0] = 14u;
    s.record[0][0] = 18u; s.record[0][1] = 3u; s.record[0][2] = 24u;
    SAMPLE();
    s.hit_overlap[0] = 1u;
    s.new_motion[1] = 1u; s.state[1] = 15u; s.move[1] = 0x15cu;
    SAMPLE();
    expect("frame data tracks class 14 down attacks", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->move == 0x130u &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* Throw attempt (class 16) keeps its own frame record and shows KND on catch
       (16 -> 4 vs defender 10); hold attempt (class 5 -> 6 vs defender 11) too. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x080u; s.state[0] = 16u;
    s.record[0][0] = 5u; s.record[0][1] = 2u; s.record[0][2] = 22u;
    SAMPLE();
    s.state[0] = 4u; s.move[0] = 0x200u; s.new_motion[0] = 1u;
    s.record[0][0] = 0u; s.record[0][1] = 0u; s.record[0][2] = 0u;
    s.state[1] = 10u; s.move[1] = 0x201u; s.new_motion[1] = 1u;
    SAMPLE();
    expect("frame data throw keeps attempt frames and shows KND",
        recomp_combo_hud_frame_data(0u)->move == 0x080u &&
        recomp_combo_hud_frame_data(0u)->startup == 5u &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    memset(&s, 0, sizeof s);
    s.started[1] = 1u; s.move[1] = 0x06du; s.state[1] = 5u;
    s.record[1][0] = 0u; s.record[1][1] = 18u; s.record[1][2] = 12u;
    SAMPLE();
    s.state[1] = 6u; s.move[1] = 0x210u; s.new_motion[1] = 1u;
    s.record[1][0] = 0u; s.record[1][1] = 0u; s.record[1][2] = 0u;
    s.state[0] = 11u; s.move[0] = 0x211u; s.new_motion[0] = 1u;
    SAMPLE();
    expect("frame data hold keeps attempt frames and shows KND",
        recomp_combo_hud_frame_data(1u)->move == 0x06du &&
        recomp_combo_hud_frame_data(1u)->active == 18u &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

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
    expect("frame data online outside a rollback fight", recomp_combo_hud_frame_data(0u)->valid == false &&
        draw_panel() && !panel_snap.visible);
    /* A Live fight on rollback: the DOA6 panel follows it in its own battle mode,
       with the frame meter off online. */
    rollback_active = true;
    panel_draw(); /* the fight's first present: it starts clean */
    s.started[0] = 1u; s.record[0][0] = 12u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    *recomp_memory(BATTLE_MODE, 1u) = 4u;
    present_panel();
    expect("frame data over a Live fight", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->move == 0x321u && panel_snap.visible && panel_snap.online &&
        panel_snap.side[0].valid && !panel_snap.meter.visible &&
        recomp_frame_meter_length() == 0u);
    /* A rewind puts both move tracking and live_side (combo/max_combo) back, so
       frames run again count once. */
    unsigned char saved[512];
    expect("frame data state fits", recomp_combo_hud_frame_state_size() <= sizeof saved);
    s.combo_damage[0] = 42u;
    SAMPLE();
    recomp_combo_hud_frame_state_save(saved);
    s.started[0] = 1u; s.move[0] = 0x322u; s.combo_damage[0] = 99u;
    SAMPLE();
    recomp_combo_hud_frame_state_restore(saved);
    RecompOverlayFrameData restored_snap;
    recomp_frame_data_snapshot(&restored_snap);
    expect("frame data rewinds move and live combo state",
        recomp_combo_hud_frame_data(0u)->move == 0x321u &&
        restored_snap.side[0].combo_damage == 42u && restored_snap.side[0].max_combo == 42u);
    rollback_active = false;
    present_panel();
    expect("frame data leaves with the Live fight", !panel_snap.visible);
    /* Its end is seen at a present, with no hit pass before the next fight. */
    rollback_active = true;
    present_panel();
    expect("the next Live fight starts clean", !recomp_combo_hud_frame_data(0u)->valid && !panel_snap.visible);
    rollback_active = false;
    recomp_combo_hud_set_frame_data_online(false);
    set_sparring_fight(); /* the Live fight left battle mode 4; the meter records only in Sparring */

    /* A measurement ends without a result when it stops meaning its move's
       frame data: the attacker starting another move, the defender leaving
       stun without becoming actionable, a trade, or a stray contact. */
#define CONTACT_AT(move_id, defender, defender_class, defender_move, level) do { \
        recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true); \
        memset(&s, 0, sizeof s); \
        s.started[0] = 1u; s.move[0] = (move_id); s.state[0] = 3u; \
        s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u; \
        SAMPLE(); \
        s.hit_overlap[0] = 1u; \
        s.new_motion[defender] = 1u; s.state[defender] = (defender_class); s.move[defender] = (defender_move); \
        s.counter[defender] = (level); \
        SAMPLE(); } while (0)
#define CONTACT(move_id, defender, defender_class, defender_move) \
    CONTACT_AT(move_id, defender, defender_class, defender_move, 0u)
#define CONTACT_AND_HIT(move_id, defender) CONTACT(move_id, defender, 9u, 0x1eu)
    CONTACT_AND_HIT(0x10u, 1u);
    s.started[0] = 1u; s.move[0] = 0x11u;           /* a string: the next move before the first is free */
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a new move before free drops the measure",
        recomp_combo_hud_frame_data(0u)->move == 0x11u && recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Repeating the exact same move id after recovering must not stamp the
       earlier hit's advantage onto the new whiffed move. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 0u; SAMPLE();                      /* attacker free on frame 3 */
    s.started[0] = 1u; s.move[0] = 0x10u; s.state[0] = 3u; /* same move id started again */
    s.record[0][0] = 10u; s.record[0][1] = 2u; s.record[0][2] = 20u;
    SAMPLE();
    s.actionable[1] = 1u; SAMPLE();                 /* defender recovers from the first hit */
    expect("frame data: repeating the same move id does not inherit old advantage",
        recomp_combo_hud_frame_data(0u)->move == 0x10u &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT_AND_HIT(0x10u, 1u);
    s.state[1] = 3u; SAMPLE();                      /* defender leaves stun without actionable */
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: the defender acting early drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 9u; s.move[0] = 0x1eu; s.new_motion[0] = 1u; SAMPLE(); /* attacker struck out of move */
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: an attacker struck out of its move drops the measure",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Simultaneous trade: both sides are struck into stun on the impact frame;
       neither gets a bogus advantage. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x10u; s.state[0] = 3u; s.record[0][0] = 10u;
    s.started[1] = 1u; s.move[1] = 0x20u; s.state[1] = 3u; s.record[1][0] = 12u;
    SAMPLE();
    s.hit_overlap[0] = 1u; s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 9u; s.move[0] = 0x1eu;
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x1eu;
    SAMPLE();
    s.state[0] = 0u; s.state[1] = 0u; SAMPLE();
    expect("frame data: simultaneous trade yields no advantage",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A stray hit after the attacker is idle keeps the previous real result. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.state[0] = 0u; SAMPLE();                      /* frame 3: attacker free */
    s.actionable[1] = 1u; SAMPLE();                 /* frame 4: defender free (+1) */
    expect("frame data: the real hit is measured",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x1eu; s.actionable[1] = 0u; SAMPLE();
    for (unsigned i = 0u; i < 90u; ++i) SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a stray hit after the attacker is free shows no advantage",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_HIT &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    /* A stray contact while a watch is armed spoils it (for guard). */
    CONTACT(0x10u, 1u, 7u, 0x04u);
    s.state[0] = 0u; SAMPLE();
    s.new_motion[1] = 1u; s.state[1] = 7u; s.move[1] = 0x05u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a second contact with the attacker idle drops a guard watch",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* The watch gives up 240 frames after the contact: a stun freed on frame
       240 is measured, one freed a frame later is not. */
    for (unsigned late = 0u; late < 2u; ++late) {
        CONTACT_AND_HIT(0x10u, 1u);                 /* frame 1 start, frame 2 contact */
        s.state[0] = 0u; SAMPLE();                  /* frame 3: attacker free */
        for (unsigned frame_no = 4u; frame_no < 242u + late; ++frame_no) SAMPLE();
        s.actionable[1] = 1u; SAMPLE();             /* frame 242 or 243 */
        const RecompFrameDataMove *timed = recomp_combo_hud_frame_data(0u);
        if (late == 0u)
            expect("frame data: a stun freed within 240 frames is measured",
                timed->outcome == RECOMP_FRAME_DATA_HIT && timed->advantage == 239);
        else
            expect("frame data: a stun still held after 240 frames is dropped",
                timed->outcome == RECOMP_FRAME_DATA_NONE);
    }

    /* A guard (class 7) that chains onto another reaction or a knockdown is dropped. */
    CONTACT(0x10u, 1u, 7u, 0x04u);
    s.state[0] = 0u; SAMPLE();
    s.move[1] = 0x1eeu; s.state[1] = 9u; SAMPLE();
    s.state[1] = 12u; SAMPLE();
    s.state[1] = 0u; s.move[1] = 0u; SAMPLE();
    expect("frame data: a guard that chains onto another reaction is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Launches and strike knockdowns: class 9 with move >= 0xee, class 15, or
       class 10/11 are KND immediately; plain hit stun ending in 12/15 or
       class 9 >= 0xee is KND; class 13 (wake-up/special) is NOT a knockdown. */
    CONTACT(0x10u, 1u, 9u, 0xeeu);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: class 9 move >= 0xee is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "KND") == 0);

    for (unsigned thrown = 10u; thrown <= 11u; ++thrown) {
        CONTACT(0x10u, 1u, thrown, 0x201u);
        recomp_combo_hud_frame_data_text(0u, &text);
        expect("frame data: a thrown or launched defender is a knockdown",
            recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN &&
            strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "KND") == 0);
        s.state[0] = 0u; SAMPLE();
        s.state[1] = 12u; SAMPLE();                  /* later frames change nothing */
        s.state[1] = 0u; SAMPLE();
        expect("frame data: a knockdown result stays",
            recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);
    }

    CONTACT_AND_HIT(0x10u, 1u);
    SAMPLE();
    s.state[1] = 15u; s.move[1] = 0x15cu; SAMPLE(); /* hit stun transitions to grounded */
    s.state[0] = 0u; SAMPLE();
    expect("frame data: a hit stun that ends grounded (15) is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    CONTACT_AND_HIT(0x10u, 1u);
    SAMPLE();
    s.state[1] = 12u; SAMPLE();                     /* hit stun transitions to downed (12) */
    s.state[0] = 0u; SAMPLE();
    expect("frame data: a hit stun that ends downed (12) is a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    CONTACT_AND_HIT(0x10u, 1u);
    SAMPLE();
    s.state[1] = 13u; SAMPLE();                     /* class 13 is wake-up/special, not KND */
    s.state[0] = 0u; SAMPLE();
    expect("frame data: class 13 is not misclassified as a knockdown",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* Critical stun (class 8, with CRITICAL == 1 or CRITICAL == 2) is CR. */
    CONTACT(0x10u, 1u, 8u, 0x32u);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: class 8 critical stun is CR",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL &&
        strcmp(text.outcome, "On Hit") == 0 && strcmp(text.value, "CR") == 0);

    /* Counter hits: the game's counter level on the defender (0xdf3c30) is
       1 for a high counter hit and 2 or 4 for a counter hit, and 3 (a hit on
       a stunned fighter) or 0 are plain hits. The tag follows the result. */
    for (unsigned level = 0u; level <= 4u; ++level) {
        CONTACT_AT(0x10u, 1u, 9u, 0x1eu, level);
        s.state[0] = 0u; SAMPLE();
        s.actionable[1] = 1u; SAMPLE();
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

    /* A critical stun and a knockdown carry the tag too; a guard never does. */
    CONTACT_AT(0x10u, 1u, 8u, 0x32u, 1u);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a critical stun carries the tag", strcmp(text.value, "CR HCH") == 0);
    CONTACT_AT(0x10u, 1u, 9u, 0xeeu, 2u);
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a knockdown carries the tag", strcmp(text.value, "KND CH") == 0);
    CONTACT_AT(0x10u, 1u, 7u, 0x04u, 1u);
    s.state[0] = 0u; SAMPLE();
    s.actionable[1] = 1u; SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data: a guard carries no counter tag",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(0u)->counter == 0u && strcmp(text.value, "+1") == 0);

    /* A hit chain onto a different plain hit reaction is dropped. */
    CONTACT_AND_HIT(0x10u, 1u);
    s.move[1] = 0x1fu; s.state[1] = 9u; SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: a hit chain onto another reaction is dropped",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A move whose class changes a frame after its start is still tracked,
       and so is one the game set without fighter_move_start. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x20u; s.state[0] = 0u;     /* start before class is an attack */
    s.record[0][0] = 12u; s.record[0][1] = 3u; s.record[0][2] = 18u;
    SAMPLE();
    expect("frame data: a start before the class tracks nothing yet", recomp_combo_hud_frame_data(0u)->valid == false);
    s.state[0] = 3u;
    SAMPLE();
    expect("frame data: the class following a start tracks the move",
        recomp_combo_hud_frame_data(0u)->valid && recomp_combo_hud_frame_data(0u)->move == 0x20u &&
        recomp_combo_hud_frame_data(0u)->startup == 12u);
    s.move[0] = 0x21u; s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 14u;
    SAMPLE();                                                    /* id changed with no start */
    expect("frame data: a new move id without a start is a new move",
        recomp_combo_hud_frame_data(0u)->move == 0x21u && recomp_combo_hud_frame_data(0u)->startup == 9u);

    /* Guarded strings, reinstall resets, non-fight meter phase, and moves that
       end or cancel on a contact frame. */
#define FRESH(side, move_id) do { \
        recomp_combo_hud_set_frame_data(false); recomp_combo_hud_set_frame_data(true); \
        memset(&s, 0, sizeof s); \
        s.started[side] = 1u; s.move[side] = (move_id); s.state[side] = 3u; \
        s.record[side][0] = 15u; s.record[side][1] = 3u; s.record[side][2] = 21u; } while (0)
    /* A guarded string: the defender is still in class 7 when the next move's
       hit is guarded, so fighter_interaction_resolve sets new_motion again and
       the result is the second move's. */
    FRESH(1, 0x2b0u);
    SAMPLE();                                    /* frame 1 */
    s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* frame 2: the first guard */
    s.started[1] = 1u; s.move[1] = 0x2b1u;       /* the string's second move, while P1 is still guarding */
    SAMPLE();                                    /* frame 3 */
    s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x1f1u; /* second guarded hit, still class 7 */
    SAMPLE();                                    /* frame 4 */
    SAMPLE();                                    /* frame 5 */
    s.actionable[0] = 1u; s.state[1] = 0u;
    SAMPLE();                                    /* frame 6: both free together */
    expect("frame data: the second guarded hit of a string is a new guard",
        recomp_combo_hud_frame_data(1u)->move == 0x2b1u &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(1u)->advantage == 0);

    /* A defender already in class 7 on the first sample (no new contact) is not a contact. */
    FRESH(0, 0x2a5u);
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.state[1] = 0u; SAMPLE();
    expect("frame data: no guard on the first sample after enabling",
        recomp_combo_hud_frame_data(0u)->valid && recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A reinstall with the panel still on forgets the move and the meter, so
       the next guard still shows cleanly. */
    FRESH(0, 0x2a5u);
    s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    SAMPLE();
    recomp_combo_hud_install();
    expect("frame data: a reinstall forgets the move and the meter",
        !recomp_combo_hud_frame_data(0u)->valid && recomp_frame_meter_length() == 0u);
    s.state[0] = 3u; s.state[1] = 0u; s.started[0] = 1u;
    SAMPLE();
    s.hit_overlap[0] = 1u;
    s.new_motion[1] = 1u; s.state[1] = 7u; s.move[1] = 0x1f0u;
    SAMPLE();
    s.state[0] = 0u; SAMPLE();
    s.actionable[1] = 1u; SAMPLE();
    expect("frame data: a guard after reinstall still measures",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(0u)->advantage == 1);

    /* A non-attack, non-reaction class (13 wake-up/special, or >= 17) is idle
       on the meter, not recovery. */
    FRESH(0, 0x2a5u);
    SAMPLE();
    s.state[0] = 13u;
    SAMPLE();
    expect("frame data: a non-fight class is an idle meter phase",
        recomp_frame_meter_length() == 2u && recomp_frame_meter_phase(0u, 1u) == RECOMP_METER_IDLE);

    /* A move that ends into free on the contact frame is still credited to
       before[attacker], and its advantage matches the frame meter. */
    FRESH(1, 0x2b0u);
    SAMPLE();                                    /* frame 1 */
    s.state[1] = 0u; s.hit_overlap[1] = 1u;
    s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();                                    /* frame 2: attacker ends free on the guard frame */
    SAMPLE();                                    /* frame 3 */
    s.actionable[0] = 1u;
    SAMPLE();                                    /* frame 4: defender actionable (+2) */
    expect("frame data: a move that ends on the guard frame is credited",
        recomp_combo_hud_frame_data(1u)->move == 0x2b0u &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_GUARD &&
        recomp_combo_hud_frame_data(1u)->advantage == 2);

    /* Cancelling into another move (or restarting the same move id) after a
       guard drops the earlier watch and gives the new move no outcome. */
    FRESH(1, 0x2b0u);
    SAMPLE();
    s.hit_overlap[1] = 1u; s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();
    s.started[1] = 1u; s.move[1] = 0x2b1u;
    SAMPLE();                                    /* cancel into another move */
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a cancel after a guard does not credit the new move",
        recomp_combo_hud_frame_data(1u)->move == 0x2b1u &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);

    FRESH(1, 0x2b0u);
    SAMPLE();
    s.hit_overlap[1] = 1u; s.new_motion[0] = 1u; s.state[0] = 7u; s.move[0] = 0x1f0u;
    SAMPLE();
    s.started[1] = 1u; s.move[1] = 0x2b0u;
    SAMPLE();                                    /* same-move-id cancel */
    s.state[0] = 0u; s.state[1] = 0u;
    SAMPLE();
    expect("frame data: a same-move cancel after a guard does not credit the restarted move",
        recomp_combo_hud_frame_data(1u)->move == 0x2b0u &&
        recomp_combo_hud_frame_data(1u)->outcome == RECOMP_FRAME_DATA_NONE);

    /* A long stun combo (the defender stays in hit stun past the meter's 80
       frames): the bars scroll to the latest frames and the Skill Info row and
       meter summary both follow the follow-up move. */
    FRESH(0, 0x2a5u);
    SAMPLE();                                    /* frame 1: the first move starts */
    s.hit_overlap[0] = 1u; s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x1eu;
    SAMPLE();                                    /* frame 2: it hits */
    for (unsigned i = 0u; i < 98u; ++i) SAMPLE(); /* the defender stays stunned; the move is held in recovery */
    s.state[0] = 0u;
    SAMPLE();                                    /* frame 101: the attacker is free, the defender still stunned */
    s.started[0] = 1u; s.move[0] = 0x2a6u; s.state[0] = 3u;
    s.record[0][0] = 9u; s.record[0][1] = 1u; s.record[0][2] = 12u;
    SAMPLE();                                    /* frame 102: the follow-up starts */
    for (unsigned i = 0u; i < 3u; ++i) SAMPLE();
    RecompFrameMeterSummary meter_sum;
    expect("frame data: a long stun combo scrolls the meter to the follow-up move",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 1u) == RECOMP_METER_STARTUP &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 4u) == RECOMP_METER_STARTUP &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 5u) == RECOMP_METER_IDLE &&
        recomp_frame_meter_phase(1u, 0u) == RECOMP_METER_HIT_STUN);
    expect("frame data: a long stun combo's Skill Info and summary follow the follow-up move",
        recomp_combo_hud_frame_data(0u)->move == 0x2a6u && recomp_combo_hud_frame_data(0u)->startup == 9u &&
        recomp_frame_meter_summary(&meter_sum) && meter_sum.startup == 4u);
#undef FRESH

    /* Strike priority in frame data: priority 0..9 (including 0, the highest)
       is shown on strikes and preserved across rollback save/restore. */
    recomp_combo_hud_set_frame_data(false);
    recomp_combo_hud_set_frame_data(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x105u; s.state[0] = 3u;
    s.record[0][0] = 16u; s.record[0][1] = 3u; s.record[0][2] = 24u;
    s.has_priority[0] = 1u; s.priority[0] = 0u; /* wake-up kick / unblockable */
    SAMPLE();
    recomp_combo_hud_frame_data_text(0u, &text);
    expect("frame data shows priority 0 on strikes", recomp_combo_hud_frame_data(0u)->has_priority &&
        recomp_combo_hud_frame_data(0u)->priority == 0u &&
        strcmp(text.frames, "P1  Str 16  Act 3  Rcv 24  Pri 0") == 0);
    {
        unsigned char pri_saved[512];
        expect("frame data priority state fits", recomp_combo_hud_frame_state_size() <= sizeof pri_saved);
        recomp_combo_hud_frame_state_save(pri_saved);
        s.started[0] = 1u; s.move[0] = 0x106u; s.state[0] = 3u;
        s.record[0][0] = 9u; s.record[0][1] = 2u; s.record[0][2] = 12u;
        s.has_priority[0] = 1u; s.priority[0] = 9u;
        SAMPLE();
        recomp_combo_hud_frame_data_text(0u, &text);
        expect("frame data shows priority 9 on jabs", recomp_combo_hud_frame_data(0u)->has_priority &&
            recomp_combo_hud_frame_data(0u)->priority == 9u &&
            strcmp(text.frames, "P1  Str 9  Act 2  Rcv 12  Pri 9") == 0);
        recomp_combo_hud_frame_state_restore(pri_saved);
        expect("frame data rewind restores strike priority", recomp_combo_hud_frame_data(0u)->has_priority &&
            recomp_combo_hud_frame_data(0u)->priority == 0u);
    }

    /* Hooks: record reading, strike priority, bank/move/paired bounds, CRITICAL == 2,
       counter level after hit pass, fight reset hook, and Sparring-only gating. */
    begin(false);
    set_sparring_fight();
    recomp_combo_hud_set_frame_data(true);
    recomp_combo_hud_set_frame_data_online(false);
    put_u32(FRAME_SECTIONS + 0x00u * 4u, 0x80000000u | SEC0_TABLE);
    put_u32(FRAME_SECTIONS + 0x02u * 4u, 0x80000000u | SEC2_TABLE);
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x80000000u | MOVE_TABLE); /* bank 0 cached pointer */
    put_u32(FRAME_SECTIONS + (1u * 0x21u + 0x00u) * 4u, 0x80000000u | SEC0_TABLE_P2);
    put_u32(FRAME_SECTIONS + (1u * 0x21u + 0x02u) * 4u, 0x80000000u | SEC2_TABLE_P2);
    put_u32(FRAME_SECTIONS + (1u * 0x21u + 0x14u) * 4u, 0x80000000u | MOVE_TABLE_P2); /* bank 1 */
    *recomp_memory(FRAME_BANK + FRAME_FIGHTER_STRIDE, 1u) = 1u;
    put_u16(MOVE_TABLE + 5u * 12u, 11u);
    put_u16(MOVE_TABLE + 5u * 12u + 2u, 3u);
    put_u16(MOVE_TABLE + 5u * 12u + 4u, 17u);
    *recomp_memory(SEC0_TABLE + 4u + 5u * 8u, 1u) = 4u; /* hit slot 4 */
    *recomp_memory(SEC2_TABLE + 4u * 0x24u + 0x1eu, 1u) = 6u; /* priority 6 */
    put_u16(MOVE_TABLE_P2 + 7u * 12u, 16u);
    put_u16(MOVE_TABLE_P2 + 7u * 12u + 2u, 2u);
    put_u16(MOVE_TABLE_P2 + 7u * 12u + 4u, 23u);
    *recomp_memory(SEC0_TABLE_P2 + 4u + 7u * 8u, 1u) = 2u; /* partner hit slot 2 */
    *recomp_memory(SEC2_TABLE + 2u * 0x24u + 0x1eu, 1u) = 3u; /* side 0's own section 2 */
    *recomp_memory(SEC2_TABLE_P2 + 2u * 0x24u + 0x1eu, 1u) = 8u; /* partner's section 2 (must not be used) */
    put_u16(FRAME_MOVE_ID, 5u);
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    put_u32(recomp_runtime.registers.esp + 8u, 0u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hook reads the game's record and priority", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->startup == 11u && recomp_combo_hud_frame_data(0u)->active == 3u &&
        recomp_combo_hud_frame_data(0u)->recovery == 17u &&
        recomp_combo_hud_frame_data(0u)->has_priority && recomp_combo_hud_frame_data(0u)->priority == 6u);
    /* Paired motion (0x87ae66 == 1) reads section 0 from partner's bank, section 2 from side's own bank. */
    *recomp_memory(FRAME_PAIRED, 1u) = 1u;
    put_u16(FRAME_MOVE_ID, 7u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hook reads partner bank when paired", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->startup == 16u && recomp_combo_hud_frame_data(0u)->active == 2u &&
        recomp_combo_hud_frame_data(0u)->recovery == 23u &&
        recomp_combo_hud_frame_data(0u)->has_priority && recomp_combo_hud_frame_data(0u)->priority == 3u);
    /* Non-strike classes (hold 5, down attack 14, throw 16) skip priority even
       with section 2 mapped (slot 4 has priority 6). */
    *recomp_memory(FRAME_PAIRED, 1u) = 0u;
    put_u16(FRAME_MOVE_ID, 5u);
    {
        static const uint8_t non_strikes[] = { 5u, 14u, 16u };
        for (size_t i = 0; i < sizeof(non_strikes); ++i) {
            *recomp_memory(FRAME_CLASS, 1u) = non_strikes[i];
            recomp_combo_hud_lookup_manual(MOVE_START)();
            recomp_combo_hud_lookup_manual(HIT_PASS)();
            recomp_combo_hud_frame_data_text(0u, &text);
            expect("frame data hook omits priority for non-strikes", recomp_combo_hud_frame_data(0u)->valid &&
                !recomp_combo_hud_frame_data(0u)->has_priority &&
                strcmp(text.frames, "P1  Str 11  Act 3  Rcv 17") == 0);
        }
    }
    /* Out-of-RAM section 2 or 0xff hit slot safely omits priority without aborting. */
    put_u32(FRAME_SECTIONS + 0x02u * 4u, 0xdeadbeefu);
    *recomp_memory(FRAME_CLASS, 1u) = 2u; /* moving strike */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hook omits priority when section 2 is unmapped", recomp_combo_hud_frame_data(0u)->valid &&
        !recomp_combo_hud_frame_data(0u)->has_priority);
    put_u32(FRAME_SECTIONS + 0x02u * 4u, 0x80000000u | SEC2_TABLE);
    *recomp_memory(SEC0_TABLE + 4u + 5u * 8u, 1u) = 0xffu; /* NO_HIT_SLOT */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data hook omits priority on 0xff hit slot", recomp_combo_hud_frame_data(0u)->valid &&
        !recomp_combo_hud_frame_data(0u)->has_priority);
    *recomp_memory(SEC0_TABLE + 4u + 5u * 8u, 1u) = 4u;
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    put_u16(FRAME_MOVE_ID, 5u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();

    /* Class 8 >= 0xee (unholdable critical stun, CRITICAL == 2) is CR, and the
       hit pass reads the defender's counter level (0xdf3c30) after its own
       processing; a follow-up launcher (class 9 >= 0xee) while CRITICAL is
       still stale 1/2 before fighter_critical_stun_update clears it must report
       KND, not CR. */
    *recomp_memory(FRAME_HIT_OVERLAP, 1u) = 1u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 1u;
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 8u;
    put_u16(FRAME_MOVE_ID + FRAME_FIGHTER_STRIDE, 0x106u);
    critical[1] = 2u;
    counter_level[1] = 1u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    *recomp_memory(FRAME_HIT_OVERLAP, 1u) = 0u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 0u;
    counter_level[1] = 0u;
    expect("frame data hook reads class 8 >= 0xee as CR",
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_CRITICAL);
    RecompFrameDataText hooked;
    recomp_combo_hud_frame_data_text(0u, &hooked);
    expect("frame data hook reads the counter level", strcmp(hooked.value, "CR HCH") == 0);

    /* Launch out of critical stun while 0xdf38c0 is still non-zero. */
    put_u16(MOVE_TABLE + 6u * 12u, 14u);
    put_u16(MOVE_TABLE + 6u * 12u + 2u, 2u);
    put_u16(MOVE_TABLE + 6u * 12u + 4u, 21u);
    put_u16(FRAME_MOVE_ID, 6u);
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    recomp_combo_hud_lookup_manual(MOVE_START)();
    *recomp_memory(FRAME_HIT_OVERLAP, 1u) = 1u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 1u;
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 9u;
    put_u16(FRAME_MOVE_ID + FRAME_FIGHTER_STRIDE, 0xeeu);
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    *recomp_memory(FRAME_HIT_OVERLAP, 1u) = 0u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 0u;
    critical[1] = 0u;
    expect("frame data launch out of critical stun reports KND despite stale 0xdf38c0",
        recomp_combo_hud_frame_data(0u)->move == 6u &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* Frame-1 hold catch: fighter_move_start starts class 5 hold 0x6d, then
       fighter_interaction_resolve switches P1 to class 6 and P2 to class 11
       before the first hit pass ever sees class 5. */
    put_u16(MOVE_TABLE + 0x6du * 12u, 0u);
    put_u16(MOVE_TABLE + 0x6du * 12u + 2u, 18u);
    put_u16(MOVE_TABLE + 0x6du * 12u + 4u, 12u);
    put_u16(FRAME_MOVE_ID, 0x6du);
    *recomp_memory(FRAME_CLASS, 1u) = 5u;
    put_u32(recomp_runtime.registers.esp + 8u, 0u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    put_u16(FRAME_MOVE_ID, 0x210u);
    *recomp_memory(FRAME_CLASS, 1u) = 6u;
    *recomp_memory(FRAME_NEW_MOTION, 1u) = 1u;
    put_u16(FRAME_MOVE_ID + FRAME_FIGHTER_STRIDE, 0x211u);
    *recomp_memory(FRAME_CLASS + FRAME_FIGHTER_STRIDE, 1u) = 11u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 1u;
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    *recomp_memory(FRAME_NEW_MOTION, 1u) = 0u;
    *recomp_memory(FRAME_NEW_MOTION + FRAME_FIGHTER_STRIDE, 1u) = 0u;
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    put_u16(FRAME_MOVE_ID, 5u);
    expect("frame data frame-1 hold catch keeps hold record and reports KND",
        recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->move == 0x6du &&
        recomp_combo_hud_frame_data(0u)->active == 18u &&
        recomp_combo_hud_frame_data(0u)->recovery == 12u &&
        !recomp_combo_hud_frame_data(0u)->has_priority &&
        recomp_combo_hud_frame_data(0u)->outcome == RECOMP_FRAME_DATA_KNOCKDOWN);

    /* Non-attack classes skip frame_record reads (unmapped table would abort). */
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0xdeadbeefu);
    *recomp_memory(FRAME_CLASS, 1u) = 7u; /* guard stun */
    put_u16(FRAME_MOVE_ID, 0x27cu);
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x80000000u | MOVE_TABLE);
    *recomp_memory(FRAME_CLASS, 1u) = 3u;
    put_u16(FRAME_MOVE_ID, 5u);

    /* battle_fight_state_reset clears tracked moves and the frame meter (Sparring reset / new match). */
    recomp_combo_hud_lookup_manual(FIGHT_RESET)();
    expect("frame data fight reset clears tracked moves",
        !recomp_combo_hud_frame_data(0u)->valid && recomp_frame_meter_length() == 0u);

    /* Out-of-bounds bank (>= 4) or move (>= 0x400) or record past RAM reads as none
       without touching unmapped memory. */
    *recomp_memory(FRAME_BANK, 1u) = 99u;
    put_u16(FRAME_MOVE_ID, 5u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data out-of-bounds bank reads as none", !recomp_combo_hud_frame_data(0u)->valid);
    *recomp_memory(FRAME_BANK, 1u) = 0u;
    put_u16(FRAME_MOVE_ID, 0x400u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data move >= 0x400 reads as none", !recomp_combo_hud_frame_data(0u)->valid);
    put_u16(FRAME_MOVE_ID, 5u);
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x03fffff0u);
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data record past guest RAM reads as none", !recomp_combo_hud_frame_data(0u)->valid);
    put_u32(FRAME_SECTIONS + 0x14u * 4u, 0x80000000u | MOVE_TABLE);

    /* Outside Sparring/Training, hooks track nothing and clear stale moves. */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data tracks in Sparring", recomp_combo_hud_frame_data(0u)->valid);
    *recomp_memory(BATTLE_MODE, 1u) = 0u; /* Versus */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data clears and ignores non-Sparring fights", !recomp_combo_hud_frame_data(0u)->valid);
    *recomp_memory(BATTLE_MODE, 1u) = 10u; /* Training */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    expect("frame data tracks in Training", recomp_combo_hud_frame_data(0u)->valid &&
        recomp_combo_hud_frame_data(0u)->startup == 11u);
    set_sparring_fight();
    /* A Live session in between drops what was tracked: its clock stopped. */
    recomp_combo_hud_lookup_manual(MOVE_START)();
    recomp_combo_hud_lookup_manual(HIT_PASS)();
    recomp_combo_hud_set_frame_data_online(true);
    recomp_combo_hud_set_frame_data_online(false);
    expect("going online drops the tracked move", recomp_combo_hud_frame_data(0u)->valid == false);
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
        strcmp(text.frames, "P1  Str 12  Act 2  Rcv 19") == 0);

    /* DOA6 Skill Info fields: damage/revision, combo/max combo, critical damage,
       status, facing, move type/tracking, F4 page cycling and F5 display lock. */
    recomp_frame_data_install();
    recomp_frame_data_set_enabled(true);
    recomp_frame_data_set_online(false);
    set_sparring_fight();
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x55u; s.state[0] = 3u;
    s.record[0][0] = 14u; s.record[0][1] = 4u; s.record[0][2] = 5u;
    s.move_damage[0] = 37u;
    s.combo_damage[0] = 37u;
    s.crit_damage[0] = 20u; s.crit_limit[0] = 60u;
    s.crouching[0] = 1u; s.facing_away[0] = 1u;
    s.move_category[0] = 3u; /* MID K */
    s.move_kind[0] = RECOMP_MOVE_KIND_STRIKE;
    s.tracking[0] = RECOMP_MOVE_TRACKING_NO;
    recomp_frame_data_sample(&s);
    expect("DOA6 snapshot fields populated", draw_panel() &&
        panel_snap.page == RECOMP_FRAME_DATA_PAGE_LEFT && !panel_snap.locked &&
        panel_snap.side[0].startup == 14u && panel_snap.side[0].active == 4u && panel_snap.side[0].recovery == 5u &&
        panel_snap.side[0].damage == 37u && panel_snap.side[0].damage_pct == 100u &&
        panel_snap.side[0].combo_damage == 37u && panel_snap.side[0].max_combo == 37u &&
        panel_snap.side[0].crit_damage == 20u && panel_snap.side[0].crit_limit == 60u &&
        panel_snap.side[0].status == RECOMP_FIGHTER_STATUS_CROUCHING && panel_snap.side[0].facing == 1u &&
        panel_snap.side[0].move_category == 3u && panel_snap.side[0].move_kind == RECOMP_MOVE_KIND_STRIKE &&
        panel_snap.side[0].tracking == RECOMP_MOVE_TRACKING_NO);

    /* F4 cycles pages (Left -> Right -> Both -> Left); F5 locks the snapshot. */
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = true;
    draw_panel();
    expect("F4 switches to Right Side", panel_snap.page == RECOMP_FRAME_DATA_PAGE_RIGHT);
    draw_panel(); /* holding F4 does not re-advance */
    expect("held F4 stays on Right Side", panel_snap.page == RECOMP_FRAME_DATA_PAGE_RIGHT);
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = false;
    draw_panel();
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = true;
    draw_panel();
    expect("second F4 switches to Both Sides", panel_snap.page == RECOMP_FRAME_DATA_PAGE_BOTH);
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = false;

    host_keys[RECOMP_INPUT_HOST_KEY_F5] = true;
    draw_panel();
    expect("F5 locks display", panel_snap.locked && panel_snap.side[0].startup == 14u);
    host_keys[RECOMP_INPUT_HOST_KEY_F5] = false;
    /* A new move while locked does not overwrite the frozen snapshot. */
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x56u; s.state[0] = 3u;
    s.record[0][0] = 9u; s.record[0][1] = 2u; s.record[0][2] = 15u;
    recomp_frame_data_sample(&s);
    draw_panel();
    expect("locked snapshot preserves frozen move", panel_snap.locked && panel_snap.side[0].startup == 14u);
    /* Releasing F5 restores the live move immediately. */
    host_keys[RECOMP_INPUT_HOST_KEY_F5] = true;
    draw_panel();
    expect("releasing F5 resumes live move", !panel_snap.locked && panel_snap.side[0].startup == 9u);
    host_keys[RECOMP_INPUT_HOST_KEY_F5] = false;
    draw_panel();

    /* Alt+F4 and bound F4/F5 keys are ignored so hotkeys never clash. */
    const uint8_t page_before = panel_snap.page;
    host_keys[RECOMP_INPUT_HOST_KEY_ALT] = true;
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = true;
    draw_panel();
    expect("Alt+F4 does not cycle page", panel_snap.page == page_before);
    host_keys[RECOMP_INPUT_HOST_KEY_ALT] = false;
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = false;
    draw_panel();
    host_keys_bound[RECOMP_INPUT_HOST_KEY_F4] = true;
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = true;
    draw_panel();
    expect("bound F4 does not cycle page", panel_snap.page == page_before);
    host_keys_bound[RECOMP_INPUT_HOST_KEY_F4] = false;
    host_keys[RECOMP_INPUT_HOST_KEY_F4] = false;
    draw_panel();

    /* F5 lock survives frame_fight_reset (e.g. rollback resim across a reset). */
    host_keys[RECOMP_INPUT_HOST_KEY_F5] = true;
    draw_panel();
    host_keys[RECOMP_INPUT_HOST_KEY_F5] = false;
    expect("locked before fight reset", panel_snap.locked && panel_snap.side[0].startup == 9u);
    recomp_frame_data_lookup_manual(FIGHT_RESET)();
    draw_panel();
    expect("F5 lock persists across fight reset", panel_snap.locked && panel_snap.side[0].startup == 9u);

    /* Photo mode / overlay hidden hides Frame Data panel cleanly. */
    recomp_overlay_hud_set_hidden(true);
    expect("overlay hidden suppresses frame data snapshot", draw_panel() && !panel_snap.visible);
    recomp_overlay_hud_set_hidden(false);

    /* Hit-scaled damage survives when the attacker recovers back to neutral. */
    recomp_frame_data_set_enabled(false);
    recomp_frame_data_set_enabled(true);
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x57u; s.state[0] = 3u;
    s.record[0][0] = 12u; s.record[0][1] = 2u; s.record[0][2] = 18u;
    s.move_damage[0] = 30u;
    recomp_frame_data_sample(&s);
    memset(&s, 0, sizeof s);
    s.move[0] = 0x57u; s.state[0] = 3u; s.hit_overlap[0] = 1u;
    s.move_damage[0] = 30u; s.hit_damage[0] = 46u; s.hit_pct[0] = 125u;
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x10u;
    recomp_frame_data_sample(&s);
    memset(&s, 0, sizeof s);
    s.move[0] = 0x00u; s.state[0] = 0u; /* attacker finishes move */
    recomp_frame_data_sample(&s);
    draw_panel();
    expect("hit-scaled damage survives move recovery",
        panel_snap.side[0].damage == 46u && panel_snap.side[0].damage_pct == 125u);

    /* The next move shows its own base damage, not the last hit's stale info damage. */
    memset(&s, 0, sizeof s);
    s.started[0] = 1u; s.move[0] = 0x58u; s.state[0] = 3u;
    s.record[0][0] = 10u; s.record[0][1] = 3u; s.record[0][2] = 16u;
    s.move_damage[0] = 20u; s.hit_damage[0] = 46u; s.hit_pct[0] = 125u;
    recomp_frame_data_sample(&s);
    draw_panel();
    expect("new move ignores stale hit damage",
        panel_snap.side[0].damage == 20u && panel_snap.side[0].damage_pct == 100u);

    /* A follow-up's startup keeps base damage while the opponent is still in hit stun. */
    for (unsigned i = 0u; i < 3u; ++i) {
        memset(&s, 0, sizeof s);
        s.move[0] = 0x58u; s.state[0] = 3u;
        s.move_damage[0] = 20u; s.hit_damage[0] = 46u; s.hit_pct[0] = 125u;
        s.state[1] = 9u; s.move[1] = 0x10u;
        recomp_frame_data_sample(&s);
    }
    draw_panel();
    expect("follow-up startup ignores stale hit damage during opponent reaction",
        panel_snap.side[0].damage == 20u && panel_snap.side[0].damage_pct == 100u);
    memset(&s, 0, sizeof s);
    s.move[0] = 0x58u; s.state[0] = 3u; s.hit_overlap[0] = 1u;
    s.move_damage[0] = 20u; s.hit_damage[0] = 18u; s.hit_pct[0] = 90u;
    s.new_motion[1] = 1u; s.state[1] = 9u; s.move[1] = 0x11u;
    recomp_frame_data_sample(&s);
    draw_panel();
    expect("follow-up takes its own hit damage once it connects",
        panel_snap.side[0].damage == 18u && panel_snap.side[0].damage_pct == 90u);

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
#undef CONTACT_AT
#undef SAMPLE

    if (failures == 0) puts("combo hud tests passed");
    return failures != 0;
}
