/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "combo_hud.h"
#include "hit_voice.h"
#include "d3d8_resource_adapter.h"
#include "d3d_texture_model.h"
#include "kernel_abi.h"
#include "game_hud_text.h"
#include "runner_assets.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Battle modes 9 and 10 are Sparring and its Training: the fight HUD (0xba120)
   draws Sparring's overlay (0x291900) there, and in every other mode the
   combo counter (0xb57f0) then the hit popups (0xb8ae0, 0xb86b0, 0xb8980,
   0xb8810).

   Combo counter, per attacking side s: hits at 0x8a212c + 16 s, a frame
   timer at 0x8a2138 + 16 s (64 when a hit lands). It draws the hit digits
   (sprites 0x100a7 + digit) and HIT COMBO ! with 0x75a50 at y 0x58 +
   g_hud_y (0x8a2f4c) from origin (0, 0x220), side 1 from x 491; the units
   digit is at x 48, after a tens digit at x 67 on side 0. The hit popups
   stack from y 0x70 + g_hud_y, 19 apart. The damage line goes under the
   counter and the popups move down by its height while it shows.

   The damage side s has dealt in its combo is 0xdf4a04 + 4 (1 - s), added
   while the opponent is comboed and cleared when the combo ends (0x119420).

   Critical stun (0x114c50, 0x1124f0), per side d: 0xdf38c0 + d is 1 while it
   lasts, 0xdf3c70 + 2 d is the damage it allows (40, 60, or the opening
   hit's damage + 20) and 0xdf38d8 + 2 d the damage taken in it; past the
   allowance the stun breaks. Sparring's bar (0x28e1a0) marks what is left
   as a darker segment at the bar's draining end.

   Life bars (0xb36a0): the fill is sprite 0x1001c (texture page 2 of group
   1, an image of its own), drawn through 0xb11e0 from x (record + 0xc,
   1/16 px) at width record + 0x14 = pixels / 8, mirrored for side 0
   (0x8a09a0 = 1, side 1 0xff). 259 px are full life (0x87d498 + 2 d). */
enum {
    BATTLE_MODE = 0x0087cfa0u,
    HUD_Y = 0x008a2f4cu,
    COUNTER_HITS = 0x008a212cu,
    COUNTER_TIMER = 0x008a2138u,
    COUNTER_STRIDE = 0x10u,
    COMBO_DAMAGE = 0x00df4a04u,
    LIFE = 0x0087ae54u,              /* + 0x94 d: side d's life (16-bit) */
    SIDE_STRIDE = 0x94u,
    SINGLE_FRAMES = 64u,             /* as long as the counter shows after a hit */
    MAX_LIFE = 0x0087d498u,
    CRITICAL = 0x00df38c0u,
    CRITICAL_ALLOWS = 0x00df3c70u,
    CRITICAL_TAKEN = 0x00df38d8u,
    SPRITE_FLIP = 0x008a09a0u,
    PAUSE_MENU_OPEN = 0x0087ae02u, /* g_pause_menu_open */
    TEXTURE_PAGES = 0x0067ce78u,     /* per group: 8-byte entries, texture first */

    ATTACK_DAMAGE = 0x001159f0u,     /* adds an attack's damage to a side's pending damage */
    POPUPS_FIRST = 0x000b8ae0u,
    POPUPS_LAST = 0x000b8810u,
    SPRITE_DRAW = 0x000b11e0u,
    SPRITE = 0x00075a50u,            /* cdecl (record {id, packed position}) */
    UI_RESET = 0x0006baa0u,
    ORIGIN_X = 0x008a0980u,
    ORIGIN_Y = 0x008a0982u,
    SPRITE_SCALE = 0x008a098cu,
    SPRITE_MODE = 0x008a0999u,
    COUNTER_SCALE = 0x00415994u,     /* 0.88 */

    DIGIT_SPRITE = 0x100a7u,
    LIFE_SPRITE = 0x1001cu,
    LIFE_PAGE_GROUP = 1u,
    LIFE_PAGE = 2u,
    LIFE_PIXELS = 259u,
    DIGIT_STEP = 19u,
    LINE = 22u,                      /* the damage line's height */
};

extern void sub_001159F0(void);
extern void sub_000B8AE0(void);
extern void sub_000B8810(void);
extern void sub_000B11E0(void);

static bool enabled = true;          /* off in synctest and loopback runs */
static unsigned hud_choice = RECOMP_FIGHT_HUD_BOTH; /* PC Settings' Fight HUD */
static uint32_t life_rgb;            /* 0: the game's own colours */
static bool hud_moved;               /* the popups are moved down this frame */
static unsigned latched_damage[2];
static unsigned latched_hits[2];
/* A lone hit: the game counts no combo for it, so its damage is what the
   attack routine (0x1159f0) added to the defender's pending damage, shown
   for SINGLE_FRAMES on the counter's row. Stage hazards, walls and floors
   take life through 0x107170 instead, and do not show. */
static unsigned attack_damage[2], single_damage[2], single_frames[2];

static bool fight_hud(void)
{
    const uint8_t mode = *recomp_memory(BATTLE_MODE, 1u);
    return enabled && mode != 9u && mode != 10u;
}

static bool damage_on(void) { return (hud_choice & RECOMP_FIGHT_HUD_DAMAGE) != 0u && fight_hud(); }
static bool stun_on(void) { return (hud_choice & RECOMP_FIGHT_HUD_STUN) != 0u && fight_hud(); }

void recomp_combo_hud_set_choice(unsigned choice) { hud_choice = choice <= RECOMP_FIGHT_HUD_BOTH ? choice : RECOMP_FIGHT_HUD_BOTH; }

static unsigned counter_hits(unsigned side)
{
    return *recomp_memory_u32(COUNTER_HITS + COUNTER_STRIDE * side);
}

static bool counter_shown(unsigned side)
{
    return (int32_t)*recomp_memory_u32(COUNTER_TIMER + COUNTER_STRIDE * side) > 0 && counter_hits(side) >= 2u;
}

static bool damage_shown(unsigned side)
{
    return counter_shown(side) || single_frames[side] > 0u;
}

static void note_attack_damage(void)
{
    uint16_t before[2];
    for (unsigned d = 0u; d < 2u; ++d) before[d] = *recomp_memory_u16(LIFE + SIDE_STRIDE * d + 2u);
    sub_001159F0();
    /* Only where the line is drawn: Sparring and Training never clear it. */
    if (!damage_on()) return;
    for (unsigned d = 0u; d < 2u; ++d) {
        const uint16_t after = *recomp_memory_u16(LIFE + SIDE_STRIDE * d + 2u);
        if (after > before[d]) attack_damage[d] += after - before[d];
    }
}

/* Once a frame: an attack's damage to side d is the other side's lone-hit
   damage while that side has no combo running (from its second hit the
   game's own combo damage takes over). */
static void watch_attacks(void)
{
    for (unsigned d = 0u; d < 2u; ++d) {
        const unsigned a = 1u - d;
        if (attack_damage[d] > 0u && !counter_shown(a)) {
            single_damage[a] = attack_damage[d];
            single_frames[a] = SINGLE_FRAMES;
        } else if (single_frames[a] > 0u) {
            --single_frames[a];
        }
        if (counter_shown(a)) single_frames[a] = 0u;
        attack_damage[d] = 0u;
    }
}

/* The damage side s has dealt: the opponent's combo damage, kept after the
   combo ends while the line still shows. */
static unsigned combo_damage(unsigned side)
{
    const unsigned hits = counter_hits(side);
    if (!damage_shown(side) || hits < latched_hits[side]) latched_damage[side] = 0u;
    latched_hits[side] = damage_shown(side) ? hits : 0u;
    if (!counter_shown(side)) return single_frames[side] > 0u ? single_damage[side] : 0u;
    const unsigned now = *recomp_memory_u16(COMBO_DAMAGE + 4u * (1u - side));
    if (now > 0u) latched_damage[side] = now;
    return latched_damage[side];
}

/* ---- Guest calls ---------------------------------------------------- */

static void put16(uint32_t at, uint16_t value) { memcpy(recomp_memory(at, 2u), &value, 2u); }
static void put32(uint32_t at, uint32_t value) { memcpy(recomp_memory(at, 4u), &value, 4u); }

static uint32_t call(uint32_t address, const uint32_t *args, unsigned count)
{
    kernel_call_guest(address, args, count);
    return recomp_runtime.registers.eax;
}

/* One sprite as the counter draws it: x, y from the origin set below. */
static void draw_sprite(uint32_t record, uint32_t id, unsigned x, unsigned y)
{
    put32(record, id);
    put32(record + 4u, 0x1000000u | (y & 0xfffu) << 12 | (x & 0xfffu));
    const uint32_t args[1] = {record};
    call(SPRITE, args, 1u);
}

/* DAMAGE in the lettering of the fight's popups (CRITICAL, COUNTER, HOLD...):
   each popup word is a soft fill (pages 52, 54, 56) with an outline page under
   it. The letters are cut from the fills alone, as the counter's HIT COMBO
   above is plain white and the popups' outline speckles at this size: D of
   HOLD, A of CRITICAL, M of COMBO, C and E of CLOSE, the G being the C with
   the E's middle arm as its bar and a piece of the E's stem as its spur.
   Pieces are in texels of their word; an add-on (letter 0) goes dx into the
   letter before. Made at run time from the game's own art, once a fight has
   loaded it. */
typedef struct LabelPiece {
    uint32_t fill;
    int16_t from, to;
    int8_t top, bottom, dx, letter;
} LabelPiece;
static const LabelPiece DAMAGE_PIECES[] = {
    {0x1017du, 42, 55, 0, 15, 0, 1},   /* D of HOLD */
    {0x10165u, 61, 75, 0, 15, 0, 1},   /* A of CRITICAL */
    {0x10173u, 29, 43, 0, 15, 0, 1},   /* M of COMBO */
    {0x10165u, 61, 75, 0, 15, 0, 1},   /* A */
    {0x10166u, 1, 13, 0, 15, 0, 1},    /* C of CLOSE: the G */
    {0x10166u, 58, 62, 7, 9, 5, 0},    /*   its bar, the E's middle arm */
    {0x10166u, 52, 56, 7, 13, 8, 0},   /*   its spur, the E's stem */
    {0x10166u, 53, 64, 0, 15, 0, 1},   /* E of CLOSE */
};
enum { LABEL_W = 128, LABEL_H = 16, WORD_H = 16, LEVELS = 16 };
static uint32_t label_palette, label_colours;
static bool label_made;
static int label_width;

static float coverage(const RecompGameSprite *sprite, int x, int y)
{
    return (float)(recomp_game_sprite_colour(sprite, recomp_game_sprite_index(sprite, x, y)) >> 24) / 255.0f;
}

static bool make_damage_label(void)
{
    static float fill[LABEL_H][LABEL_W];
    static uint8_t image[LABEL_H][LABEL_W];
    memset(fill, 0, sizeof fill);
    int pen = 1, letter_pen = 1;
    for (size_t p = 0u; p < sizeof DAMAGE_PIECES / sizeof DAMAGE_PIECES[0]; ++p) {
        const LabelPiece *piece = &DAMAGE_PIECES[p];
        RecompGameSprite f;
        if (!recomp_game_sprite(piece->fill, WORD_H, &f)) return false;
        if (piece->to > f.right - f.left) return false;
        const int at = piece->letter ? pen : letter_pen + piece->dx;
        for (int y = piece->top; y < piece->bottom; ++y)
            for (int u = piece->from; u < piece->to; ++u) {
                const int x = at + u - piece->from;
                if (x < 0 || x >= LABEL_W) continue;
                const float pf = coverage(&f, u, y);
                if (pf > fill[y][x]) fill[y][x] = pf;
            }
        if (piece->letter) {
            letter_pen = pen;
            pen += piece->to - piece->from + 1;
        }
    }
    for (int y = 0; y < LABEL_H; ++y)
        for (int x = 0; x < LABEL_W; ++x)
            image[y][x] = (uint8_t)lrintf(fill[y][x] * (LEVELS - 1));
    recomp_runner_sprite_pixels(RECOMP_RUNNER_SPRITE_DAMAGE_LABEL, &image[0][0]);
    label_width = pen < LABEL_W ? pen : LABEL_W;
    recomp_runner_sprite_size(RECOMP_RUNNER_SPRITE_DAMAGE_LABEL, label_width, LABEL_H - 1);
    fprintf(stderr, "recomp combo hud: DAMAGE label made, %d pixels wide\n", label_width);
    return true;
}

/* Indexed by the fill's coverage: white, as the counter's HIT COMBO is. */
static void damage_label_install(void)
{
    label_made = false;
    label_palette = recomp_runner_palette(&label_colours);
    if (label_palette == 0u) return;
    for (unsigned a = 0u; a < LEVELS; ++a) {
        const unsigned alpha = (unsigned)lrintf(255.0f * a / (float)(LEVELS - 1));
        *recomp_memory_u32(label_colours + 4u * a) = alpha << 24 | 0xffffffu;
    }
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_DAMAGE_LABEL, 7u, 4u, label_palette);
}

/* "NN DAMAGE" for side s: under the counter, its first digit under the
   counter's first, from the second hit; on the counter's own row on the
   first hit, when the game draws no counter. */
static void draw_damage(uint32_t scratch, unsigned side)
{
    const unsigned damage = combo_damage(side);
    if (!damage_shown(side) || damage == 0u) return;
    if (!label_made) label_made = make_damage_label();
    /* A lone hit draws no counter, so its digits start where a single-digit
       counter's do even if an earlier combo left ten or more hits behind. */
    const bool tens = counter_shown(side) && counter_hits(side) >= 10u;
    const unsigned first = side == 0u ? 48u : 491u + 48u - (tens ? DIGIT_STEP : 0u);
    const unsigned y = *recomp_memory_u32(HUD_Y) + 0x58u + (counter_shown(side) ? LINE : 0u);
    call(UI_RESET, NULL, 0u);
    put32(SPRITE_SCALE, *recomp_memory_u32(COUNTER_SCALE));
    put16(ORIGIN_X, 0u);
    put16(ORIGIN_Y, 0x220u);
    *recomp_memory(SPRITE_MODE, 1u) = *recomp_memory(PAUSE_MENU_OPEN, 1u) == 1u ? 4u : 2u;
    const unsigned value = damage > 9999u ? 9999u : damage;
    const unsigned digits = value >= 1000u ? 4u : value >= 100u ? 3u : value >= 10u ? 2u : 1u;
    unsigned rest = value;
    for (unsigned i = digits; i > 0u; --i) {
        draw_sprite(scratch, DIGIT_SPRITE + rest % 10u, first + DIGIT_STEP * (i - 1u), y);
        rest /= 10u;
    }
    /* The label's 15 rows sit on the digits' 21: its baseline on theirs. */
    if (label_made)
        draw_sprite(scratch, recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_DAMAGE_LABEL),
                    first + DIGIT_STEP * digits + 4u, y + 5u);
    put32(SPRITE_SCALE, 0x3f800000u);
    call(UI_RESET, NULL, 0u);
}

static void popups_first(void)
{
    hud_moved = damage_on() && (counter_shown(0u) || counter_shown(1u));
    if (hud_moved) put32(HUD_Y, *recomp_memory_u32(HUD_Y) + LINE);
    sub_000B8AE0();
}

static void popups_last(void)
{
    sub_000B8810();
    recomp_hit_voice_pump(); /* keeps a KO cry fed after the life stops changing */
    if (hud_moved) put32(HUD_Y, *recomp_memory_u32(HUD_Y) - LINE);
    hud_moved = false;
    if (!damage_on()) {
        memset(attack_damage, 0, sizeof attack_damage);
        memset(single_frames, 0, sizeof single_frames);
        return;
    }
    const uint32_t saved_esp = recomp_runtime.registers.esp, saved_eax = recomp_runtime.registers.eax;
    recomp_runtime.registers.esp -= 0x100u;
    const uint32_t scratch = recomp_runtime.registers.esp;
    watch_attacks();
    draw_damage(scratch, 0u);
    draw_damage(scratch, 1u);
    recomp_runtime.registers.esp = saved_esp;
    recomp_runtime.registers.eax = saved_eax;
}

/* ---- Life bars -------------------------------------------------------- */

/* The life texture is 8-bit, each texture page an entry {texture, palette}
   (0xaa9b0) whose palette 0xb072c binds. Its colours come from that palette,
   which other HUD pages may share, so a coloured bar gets a palette of its
   own in the runner's guest memory, the game's colours recoloured; Default
   puts the game's palette back. */
static uint32_t life_entry;          /* the page entry */
static uint32_t game_palette;        /* the palette the game gave the page */
static uint32_t own_palette, own_colours;
static uint32_t own_rgb = 0xffffffffu;

static unsigned brightness(const uint8_t *bgra)
{
    const unsigned bg = bgra[0] > bgra[1] ? bgra[0] : bgra[1];
    return bg > bgra[2] ? bg : bgra[2];
}

static void colour_life_texture(void)
{
    const uint32_t pages = *recomp_memory_u32(TEXTURE_PAGES + 4u * LIFE_PAGE_GROUP);
    if (pages == 0u) return;
    const uint32_t entry = pages + 8u * LIFE_PAGE;
    const uint32_t bound = *recomp_memory_u32(entry + 4u);
    if (bound == 0u) {
        static bool reported;
        if (!reported) {
            reported = true;
            fprintf(stderr, "recomp combo hud: life texture has no palette; colour unchanged\n");
        }
        return;
    }
    /* A new page or a reloaded group: what is bound is the game's. */
    if (entry != life_entry || (bound != own_palette && bound != game_palette) || own_palette == 0u) {
        if (entry != life_entry || bound != own_palette) game_palette = bound;
        life_entry = entry;
        own_rgb = 0xffffffffu;
    }
    if (life_rgb == 0u) {
        if (bound != game_palette) *recomp_memory_u32(entry + 4u) = game_palette;
        return;
    }
    if (own_palette == 0u) own_palette = recomp_runner_palette(&own_colours);
    uint32_t game_colours;
    if (own_palette == 0u ||
        !recomp_d3d_texture_resolve_cpu_address(*recomp_memory_u32(game_palette + 4u), &game_colours)) return;
    if (own_rgb != life_rgb || bound != own_palette) {
        const uint8_t *from = recomp_memory(game_colours, 1024u);
        uint8_t *to = recomp_memory(own_colours, 1024u);
        unsigned brightest = 1u;
        for (unsigned i = 0u; i < 1024u; i += 4u)
            if (from[i + 3u] != 0u && brightness(from + i) > brightest) brightest = brightness(from + i);
        const unsigned r = life_rgb >> 16 & 255u, g = life_rgb >> 8 & 255u, b = life_rgb & 255u;
        for (unsigned i = 0u; i < 1024u; i += 4u) {
            const unsigned v = brightness(from + i);
            const unsigned scaled = v > brightest ? brightest : v;
            to[i] = (uint8_t)(b * scaled / brightest);
            to[i + 1u] = (uint8_t)(g * scaled / brightest);
            to[i + 2u] = (uint8_t)(r * scaled / brightest);
            to[i + 3u] = from[i + 3u];
        }
        own_rgb = life_rgb;
        // A rollback to before the palette was made zeroed its header in guest RAM.
        *recomp_memory_u32(own_palette) = 0x00830001u;
        *recomp_memory_u32(own_palette + 4u) = own_colours;
        *recomp_memory_u32(entry + 4u) = own_palette;
    }
}

void recomp_combo_hud_set_life_bar_colour(unsigned colour, uint32_t custom_rgb)
{
    if (colour >= RECOMP_LIFE_BAR_COLOURS) colour = RECOMP_LIFE_BAR_DEFAULT;
    life_rgb = colour == RECOMP_LIFE_BAR_CUSTOM ? custom_rgb & 0xffffffu : RECOMP_LIFE_BAR_RGB[colour];
    if (colour == RECOMP_LIFE_BAR_CUSTOM && life_rgb == 0u) life_rgb = 0x010101u; /* black, not the default */
}

/* After a life fill, the critical stun's remaining damage as a darker segment
   at its draining end, as Sparring's bar shows it. */
static void critical_segment(uint32_t record)
{
    const unsigned side = *recomp_memory(SPRITE_FLIP, 1u) == 1u ? 0u : 1u;
    if (*recomp_memory(CRITICAL + side, 1u) != 1u) return;
    const unsigned allows = *recomp_memory_u16(CRITICAL_ALLOWS + 2u * side);
    const unsigned taken = *recomp_memory_u16(CRITICAL_TAKEN + 2u * side);
    const unsigned life = *recomp_memory_u16(MAX_LIFE + 2u * side);
    if (allows <= taken || life == 0u) return;
    float fill;
    memcpy(&fill, recomp_memory(record + 0x14u, 4u), 4u);
    float segment = (float)((allows - taken) * LIFE_PIXELS) / (float)life / 8.0f;
    if (!(fill > 0.0f)) return;
    if (segment > fill) segment = fill;
    const uint32_t saved_esp = recomp_runtime.registers.esp;
    recomp_runtime.registers.esp -= 0x40u;
    const uint32_t copy = recomp_runtime.registers.esp;
    memcpy(recomp_memory(copy, 0x20u), recomp_memory(record, 0x20u), 0x20u);
    memcpy(recomp_memory(copy + 0x14u, 4u), &segment, 4u);
    put32(copy + 0x1cu, 0x60000000u); /* black at 38%, as Sparring's 0x50000000 over its blink */
    const uint32_t args[1] = {copy};
    kernel_call_lifted(sub_000B11E0, args, 1u);
    recomp_runtime.registers.esp = saved_esp;
}

static void sprite_draw(void)
{
    const uint32_t record = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const bool life = record != 0u && *recomp_memory_u32(record + 4u) == LIFE_SPRITE;
    if (life) colour_life_texture();
    sub_000B11E0();
    if (life && stun_on()) {
        const uint32_t result = recomp_runtime.registers.eax;
        critical_segment(record);
        recomp_runtime.registers.eax = result;
    }
}

/* ---- Frame data (PC Settings' Frame Data row) ------------------------- */

/* Sparring's frame data, read from the game's own state:
   - the move id, 0x87ae62 + 0x94 side (u16), set by fighter_move_start
     (0x10cce0, cdecl (move, side, x): side is the dword at esp+8) and by the
     interaction resolver;
   - the move's own frame record: character data section 0x14, 12 bytes per
     move id, whose first three words are startup, active and recovery frames
     (fighter_move_frames_load 0x1098c0 loads them into 0x87d490, 0x87d568 and
     0x87ae04; paired motions with 0x87ae66 == 1 index the partner's bank);
   - the motion class, 0x87ae67 + 0x94 side (fighter_states_update 0x115eb0):
     0 idle/stance/walk, 1 jump/dash/free-step, 2 moving/jumping strikes,
     3 standing/crouching strikes, 4 connected thrower, 5 hold attempt,
     6 connected holder, 7 guard stun (0x114310), 8 critical stun (0x1124f0),
     9 normal hit stun (< 0xee, 0x114460) or launch/knockdown/wall (>= 0xee),
     10 being thrown, 11 being held, 12 downed, 13 wake-up/special/taunt/tag,
     14 down attack (0x1148f0), 15 grounded reaction, 16 throw attempt;
   - new_motion (0x87ae70) and hit_overlap (0x87ae72): fighter_interaction_resolve
     (0x116030) runs before fighter_hit_frame_process (0x107170) in the same
     battle_sim_task pass, setting new_motion = 1 and the reaction class on the
     defender for hits, guards, throws, holds and down attacks; motion_script_start
     clears new_motion = 0 later that frame in task 9;
   - actionable (0x87ae7c): set to 1 by motion_script_step/0xe90c0 when guard
     stun (class 7) or normal hit stun (class 9, move < 0xee) ends; the
     defender can act immediately via 0x113550 while the visual tail keeps
     playing in class 7 or 9.
   Both attacker recovery (class -> 0 in fighter_states_update, seen on the
   next hit pass) and defender stun end (actionable -> 1 in task 9, seen on the
   next hit pass) mark the exact frame_clock on which fighter_states_update
   first lets that fighter act, so advantage = defender_free - attacker_free
   with no offset. Nothing here writes guest memory. */
enum {
    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_PAIRED = 0x0087ae66u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_NEW_MOTION = 0x0087ae70u,
    FRAME_HIT_OVERLAP = 0x0087ae72u,
    FRAME_ACTIONABLE = 0x0087ae7cu,
    FRAME_FIGHTER_STRIDE = 0x94u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_BANK_LIMIT = 4u,       /* g_character_data_sections holds 4 character slots */
    FRAME_SECTIONS = 0x008a3cf8u,
    FRAME_MOVE_SECTION = 0x14u,  /* 12 bytes per move id: startup, active, recovery, ... */
    FRAME_MOVE_LIMIT = 0x400u,   /* bounds section 0x14 reads, matching hold_feedback.c */
    FRAME_PLAIN_HIT_LIMIT = 0xeeu, /* class 9 < 0xee: plain hit stun (0x114460); >= 0xee: launch/KND */
    FRAME_WATCH_LIMIT = 240u,
    GAME_MODE_STATE = 0x008a56d0u,    /* 5 while inside a match (game_mode_match_update) */
    BATTLE_STATE = 0x00878394u,       /* 2 during active fighting (battle_sim_task) */
    TASKS_SUSPENDED = 0x008783c9u,    /* non-zero while paused / frozen */
    SPARRING_MENU_OPEN = 0x00eb8672u, /* non-zero while Sparring's own settings menu is open */
    FRAME_MOVE_START = 0x0010cce0u,
    FRAME_HIT_PASS = 0x00107170u,
    FRAME_FIGHT_RESET = 0x001112e0u,
};

extern void sub_0010CCE0(void);
extern void sub_00107170(void);
extern void sub_001112E0(void);

typedef struct FrameTracker {
    bool tracking;
    uint8_t state;
    uint16_t move, frames, startup, active, recovery;
    uint32_t seq;
} FrameTracker;

typedef struct FrameWatch {
    bool active, attacker_done, defender_done;
    uint8_t attacker, defender, kind; /* 1 hit (class 9 < 0xee), 2 guard (class 7) */
    uint16_t move, defender_move;
    uint32_t seq, frame0, attacker_free, defender_free;
} FrameWatch;

static bool frame_data_on, frame_data_online;
static FrameTracker frame_track[2];
static RecompFrameDataMove frame_move[2];
static uint32_t frame_move_seq[2];
static uint32_t frame_next_seq;
static FrameWatch frame_watch[2];
static uint32_t frame_clock;
static uint16_t frame_last_move[2];
static uint8_t frame_started;
static uint8_t frame_started_state[2];
static uint16_t frame_started_move[2];
static uint16_t frame_started_record[2][3];
static int frame_trace; /* RECOMP_FRAME_DATA_TRACE, read at install: 1 events, 2 every sample too */
static uint8_t frame_trace_state[2];
static struct {
    bool valid;
    int line;
    float scale;
    int frames_w, outcome_w, space_w;
} frame_draw_metrics;

/* The hooks and the sample do nothing unless the panel is on and the game is
   offline: they read guest memory every frame. */
static bool frame_active(void) { return frame_data_on && !frame_data_online; }
static void frame_data_sync(void);
static void frame_data_reset(void);
static void frame_clear_started(void);

static bool frame_sparring_mode(void)
{
    const uint8_t mode = *recomp_memory(BATTLE_MODE, 1u);
    return mode == 9u || mode == 10u;
}

static bool frame_in_sparring_match(void)
{
    return frame_sparring_mode() && *recomp_memory(GAME_MODE_STATE, 1u) == 5u;
}

static bool frame_in_sparring_fight(void)
{
    return frame_in_sparring_match() &&
        *recomp_memory(BATTLE_STATE, 1u) == 2u &&
        *recomp_memory(TASKS_SUSPENDED, 1u) == 0u;
}

static bool frame_panel_visible(void)
{
    return frame_active() && frame_in_sparring_fight() &&
        *recomp_memory(PAUSE_MENU_OPEN, 1u) == 0u &&
        *recomp_memory(SPARRING_MENU_OPEN, 1u) == 0u;
}

/* Guest pointers name RAM in its plain, cached (0x80000000) or physical
   (0xf0000000) window; the table's live pointers are the cached ones. */
static bool frame_in_ram(uint64_t address, unsigned width)
{
    if (address > UINT32_MAX) return false;
    const uint32_t window = (uint32_t)address & ~(RECOMP_XBOX_RAM_SIZE - 1u);
    const uint32_t offset = (uint32_t)address & (RECOMP_XBOX_RAM_SIZE - 1u);
    return (window == 0u || window == RECOMP_XBOX_CACHED_ALIAS || window == RECOMP_XBOX_PHYSICAL_ALIAS) &&
        width <= RECOMP_XBOX_RAM_SIZE - offset;
}

/* The game's own frame values for a move: character data section 0x14, a
   12-byte record per move id (fighter_move_frames_load 0x1098c0 loads record
   +0, +2 and +4 into 0x87d490, 0x87d568 and 0x87ae04). The first three words
   are startup, active and recovery frames. Both the character bank and the
   table record are validated before dereferencing. */
static bool frame_record(unsigned side, uint16_t move, uint16_t out[3])
{
    out[0] = out[1] = out[2] = 0u;
    if (move == 0u || move >= FRAME_MOVE_LIMIT) return false;
    const unsigned data_side = *recomp_memory(FRAME_PAIRED + FRAME_FIGHTER_STRIDE * side, 1u) == 1u ? side ^ 1u : side;
    const uint32_t bank = *recomp_memory(FRAME_BANK + FRAME_FIGHTER_STRIDE * data_side, 1u);
    if (bank >= FRAME_BANK_LIMIT) return false;
    const uint32_t table = *recomp_memory_u32(FRAME_SECTIONS + (bank * 0x21u + FRAME_MOVE_SECTION) * 4u);
    if (table == 0u) return false;
    const uint64_t record = (uint64_t)table + (uint64_t)move * 12u;
    if (!frame_in_ram(record, 6u)) return false;
    for (unsigned i = 0u; i < 3u; ++i) out[i] = *recomp_memory_u16((uint32_t)record + 2u * i);
    return out[0] != 0u || out[1] != 0u || out[2] != 0u;
}

/* Motion classes verified from fighter_states_update (0x115eb0) and
   fighter_interaction_resolve (0x116030):
   - attacks: 2 moving/jumping strike, 3 standing/crouching strike, 5 hold
     attempt, 14 down attack, 16 throw attempt (classes 4 and 6 are connected
     throw/hold animations and do not overwrite the attempt's record);
   - free: 0 idle/walk/stance, 1 jump/dash/free-step;
   - reactions: 7 guard stun, 8 critical stun, 9 hit stun (< 0xee) or
     launch/knockdown/wall (>= 0xee), 10 thrown, 11 held, 12 downed,
     15 grounded (class 13 is wake-up/special/taunt/tag, not a reaction). */
static bool frame_attacking(unsigned state)
{
    return state == 2u || state == 3u || state == 5u || state == 14u || state == 16u;
}

static bool frame_free(unsigned state) { return state <= 1u; }

static bool frame_reaction(unsigned state)
{
    return (state >= 7u && state <= 12u) || state == 15u;
}

static bool frame_plain_hit(unsigned state, uint16_t move)
{
    return state == 9u && move < FRAME_PLAIN_HIT_LIMIT;
}

static bool frame_knockdown_reaction(unsigned state, uint16_t move)
{
    return state == 10u || state == 11u || state == 12u || state == 15u ||
        (state == 9u && move >= FRAME_PLAIN_HIT_LIMIT);
}

static void frame_publish(unsigned side)
{
    const FrameTracker *track = &frame_track[side];
    RecompFrameDataMove *move = &frame_move[side];
    /* A move with no frame record (frame_record) shows nothing rather than zeros. */
    move->valid = track->startup != 0u || track->active != 0u || track->recovery != 0u;
    move->move = track->move;
    move->startup = track->startup;
    move->active = track->active;
    move->recovery = track->recovery;
    frame_move_seq[side] = track->seq;
}

/* A measurement that no longer means what it was started for is dropped, not
   finished: the panel keeps the move's frames and shows no result. */
static void frame_watch_drop(FrameWatch *watch, const char *why)
{
    if (!watch->active) return;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x dropped at frame %u: %s\n",
            watch->attacker, watch->move, frame_clock, why);
    watch->active = false;
}

static void frame_set_result(unsigned attacker, uint16_t move_id, uint32_t seq, int outcome, const char *what)
{
    RecompFrameDataMove *move = &frame_move[attacker];
    if (move->valid && frame_move_seq[attacker] == seq && move->move == move_id) {
        move->outcome = outcome;
        move->advantage = 0;
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x hit result: %s\n", attacker, move_id, what);
}

/* `state` is the side's class in the sample that ended the move. */
static void frame_finish(unsigned side, unsigned state)
{
    FrameTracker *track = &frame_track[side];
    if (!track->tracking) return;
    frame_publish(side);
    track->tracking = false;
    FrameWatch *watch = &frame_watch[side];
    if (watch->active && watch->seq == track->seq && !watch->attacker_done) {
        /* The move ended during the previous frame's state update; this sample
           is the first frame_clock on which fighter_states_update lets the
           attacker act. A move interrupted into a reaction (a trade or hold)
           has no advantage. */
        if (frame_free(state)) {
            watch->attacker_done = true;
            watch->attacker_free = frame_clock;
        } else if (frame_reaction(state)) {
            frame_watch_drop(watch, "attacker was struck out of the move");
        }
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: END s=%u move=%03x c=%u frames=%u record=%u/%u/%u\n", side,
            track->move, frame_clock, track->frames, track->startup, track->active, track->recovery);
}

static void frame_begin(unsigned side, const RecompFrameDataSample *sample)
{
    FrameTracker *track = &frame_track[side];
    /* Starting a new move replaces this side's row, so any earlier watch for
       this attacker can no longer apply to it (even for the same move id). */
    if (frame_watch[side].active)
        frame_watch_drop(&frame_watch[side], "attacker started another move");
    if (++frame_next_seq == 0u) frame_next_seq = 1u;
    track->tracking = true;
    track->state = sample->state[side];
    track->move = sample->move[side];
    track->frames = 1u;
    track->startup = sample->record[side][0];
    track->active = sample->record[side][1];
    track->recovery = sample->record[side][2];
    track->seq = frame_next_seq;
    /* The last move's result is shown until the next move starts; this move
       has none until it connects. */
    frame_move[side].outcome = RECOMP_FRAME_DATA_NONE;
    frame_move[side].advantage = 0;
    frame_publish(side);
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: START s=%u move=%03x cls=%u c=%u record=%u/%u/%u\n",
            side, track->move, track->state, frame_clock, track->startup, track->active, track->recovery);
}

/* Classify a contact resolved on this frame by fighter_interaction_resolve:
   class 7 is guard stun, class 8 is critical stun (both holdable < 0xee and
   unholdable >= 0xee; 0xdf38c0 lags clearing until fighter_states_update and
   is not read here), class 9 with move < 0xee is normal hit stun, and class 9
   >= 0xee or 10/11/12/15 is a knockdown/launch/throw/hold. */
static void frame_contact(unsigned attacker, unsigned defender, const RecompFrameDataSample *sample)
{
    const FrameTracker *track = &frame_track[attacker];
    FrameWatch *watch = &frame_watch[attacker];
    const unsigned state = sample->state[defender];
    const uint16_t def_move = sample->move[defender];

    if (state == 8u) {
        watch->active = false;
        frame_set_result(attacker, track->move, track->seq, RECOMP_FRAME_DATA_CRITICAL, "critical stun");
        return;
    }
    if (frame_knockdown_reaction(state, def_move)) {
        watch->active = false;
        frame_set_result(attacker, track->move, track->seq, RECOMP_FRAME_DATA_KNOCKDOWN, "knocked down or launched");
        return;
    }
    uint8_t kind = 0u;
    if (state == 7u) kind = 2u;
    else if (frame_plain_hit(state, def_move)) kind = 1u;
    else return;

    watch->active = true;
    watch->attacker_done = false;
    watch->defender_done = false;
    watch->attacker = (uint8_t)attacker;
    watch->defender = (uint8_t)defender;
    watch->kind = kind;
    watch->move = track->move;
    watch->defender_move = def_move;
    watch->seq = track->seq;
    watch->frame0 = frame_clock;
    watch->attacker_free = watch->defender_free = 0u;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u %s with move %03x at frame %u (def move=%03x cls=%u)\n",
            attacker, kind == 1u ? "hits" : "is guarded by", track->move, frame_clock, def_move, state);
}

static void frame_watch_finish(FrameWatch *watch)
{
    const int advantage = (int)(watch->defender_free - watch->attacker_free);
    RecompFrameDataMove *move = &frame_move[watch->attacker];
    if (move->valid && frame_move_seq[watch->attacker] == watch->seq && move->move == watch->move) {
        move->outcome = watch->kind == 1u ? RECOMP_FRAME_DATA_HIT : RECOMP_FRAME_DATA_GUARD;
        move->advantage = advantage;
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x advantage on %s %+d (def=%u atk=%u)\n",
            watch->attacker, watch->move, watch->kind == 1u ? "hit" : "guard", advantage,
            watch->defender_free, watch->attacker_free);
    watch->active = false;
}

static void frame_watch_tick(FrameWatch *watch, const RecompFrameDataSample *sample)
{
    if (!watch->active) return;
    if (frame_clock == watch->frame0) return; /* impact frame: new_motion has not cleared actionable yet */
    if (frame_clock - watch->frame0 > FRAME_WATCH_LIMIT) {
        frame_watch_drop(watch, "timed out");
        return;
    }
    const unsigned attacker_state = sample->state[watch->attacker];
    const unsigned defender_state = sample->state[watch->defender];
    const uint16_t defender_move = sample->move[watch->defender];
    if (!watch->attacker_done && !frame_track[watch->attacker].tracking) {
        if (frame_free(attacker_state)) {
            watch->attacker_done = true;
            watch->attacker_free = frame_clock;
        } else if (frame_reaction(attacker_state)) {
            frame_watch_drop(watch, "attacker was struck");
            return;
        }
    }
    if (!watch->defender_done) {
        const bool in_stun = watch->kind == 2u ? defender_state == 7u
            : frame_plain_hit(defender_state, defender_move);
        const bool same_reaction = in_stun && defender_move == watch->defender_move;
        if (frame_free(defender_state) ||
            (same_reaction && sample->new_motion[watch->defender] == 0u && sample->actionable[watch->defender] != 0u)) {
            watch->defender_done = true;
            watch->defender_free = frame_clock;
        } else if (same_reaction) {
            /* Still locked in the same stun reaction. */
        } else if (watch->kind == 1u && frame_knockdown_reaction(defender_state, defender_move)) {
            frame_set_result(watch->attacker, watch->move, watch->seq,
                RECOMP_FRAME_DATA_KNOCKDOWN, "hit stun ended in a knockdown");
            watch->active = false;
            return;
        } else if (watch->kind == 1u && defender_state == 8u) {
            frame_set_result(watch->attacker, watch->move, watch->seq,
                RECOMP_FRAME_DATA_CRITICAL, "hit stun became critical stun");
            watch->active = false;
            return;
        } else {
            frame_watch_drop(watch, "the defender left its reaction");
            return;
        }
    }
    if (watch->attacker_done && watch->defender_done)
        frame_watch_finish(watch);
}

void recomp_combo_hud_frame_sample(const RecompFrameDataSample *sample)
{
    if (sample == NULL) return;
    if (!frame_active()) {
        frame_clear_started();
        return;
    }
    ++frame_clock;
    for (unsigned side = 0u; side < 2u && frame_trace >= 2; ++side) {
        if (sample->started[side] != 0u || sample->state[side] != frame_trace_state[side] ||
            sample->new_motion[side] != 0u || sample->hit_overlap[side] != 0u || sample->actionable[side] != 0u)
            fprintf(stderr, "recomp frame data: c=%u s=%u started=%u move=%03x cls=%u->%u new=%u ovl=%u act=%u rec=%u/%u/%u\n",
                frame_clock, side, sample->started[side], sample->move[side], frame_trace_state[side], sample->state[side],
                sample->new_motion[side], sample->hit_overlap[side], sample->actionable[side],
                sample->record[side][0], sample->record[side][1], sample->record[side][2]);
        frame_trace_state[side] = sample->state[side];
    }

    bool prev_tracking[2];
    uint8_t prev_state[2];
    uint16_t prev_move[2];
    uint32_t prev_seq[2];
    for (unsigned side = 0u; side < 2u; ++side) {
        prev_tracking[side] = frame_track[side].tracking;
        prev_state[side] = frame_track[side].state;
        prev_move[side] = frame_track[side].move;
        prev_seq[side] = frame_track[side].seq;
    }

    for (unsigned side = 0u; side < 2u; ++side) {
        FrameTracker *track = &frame_track[side];
        const unsigned state = sample->state[side];
        const bool attacking = frame_attacking(state);
        if (sample->started[side] != 0u) {
            frame_finish(side, state);
            if (attacking) frame_begin(side, sample);
        } else {
            if (track->tracking && (sample->move[side] != track->move || !attacking))
                frame_finish(side, state);
            /* A move id the game set without fighter_move_start is a start too. */
            if (!track->tracking && attacking && sample->move[side] != frame_last_move[side]) {
                frame_begin(side, sample);
            } else if (track->tracking) {
                track->state = (uint8_t)state;
                ++track->frames;
            }
        }
        /* A start whose class is not an attack yet: the move is new when it is. */
        frame_last_move[side] = sample->started[side] != 0u && !attacking ? 0xffffu : sample->move[side];
    }
    frame_clear_started();

    /* Resolve contacts started this frame by fighter_interaction_resolve. */
    for (unsigned defender = 0u; defender < 2u; ++defender) {
        const unsigned attacker = 1u - defender;
        if (sample->new_motion[defender] == 0u || !frame_reaction(sample->state[defender])) continue;
        /* A throw attempt (16) or hold attempt (5) that connected switches the
           attacker directly into class 4/6 and the defender into class 10/11.
           A 0-frame hold can catch before the first hit pass sees class 5, so
           check both prev_tracking and the attempt recorded at fighter_move_start. */
        const bool prev_throw = prev_tracking[attacker] && prev_state[attacker] == 16u;
        const bool start_throw = sample->started[attacker] != 0u && sample->started_state[attacker] == 16u;
        const bool throw_catch = (prev_throw || start_throw) &&
            sample->state[attacker] == 4u && sample->state[defender] == 10u;
        const bool prev_hold = prev_tracking[attacker] && prev_state[attacker] == 5u;
        const bool start_hold = sample->started[attacker] != 0u && sample->started_state[attacker] == 5u;
        const bool hold_catch = (prev_hold || start_hold) &&
            sample->state[attacker] == 6u && sample->state[defender] == 11u;
        if (throw_catch || hold_catch) {
            if (frame_watch[attacker].active)
                frame_watch_drop(&frame_watch[attacker], throw_catch ? "throw connected" : "hold connected");
            uint16_t catch_move = prev_move[attacker];
            uint32_t catch_seq = prev_seq[attacker];
            if ((throw_catch && start_throw) || (hold_catch && start_hold)) {
                if (++frame_next_seq == 0u) frame_next_seq = 1u;
                RecompFrameDataMove *move = &frame_move[attacker];
                const uint16_t *rec = sample->started_record[attacker];
                move->valid = rec[0] != 0u || rec[1] != 0u || rec[2] != 0u;
                move->move = sample->started_move[attacker];
                move->startup = rec[0];
                move->active = rec[1];
                move->recovery = rec[2];
                move->outcome = RECOMP_FRAME_DATA_NONE;
                move->advantage = 0;
                frame_move_seq[attacker] = frame_next_seq;
                catch_move = move->move;
                catch_seq = frame_next_seq;
            }
            frame_set_result(attacker, catch_move, catch_seq,
                RECOMP_FRAME_DATA_KNOCKDOWN, throw_catch ? "throw connected" : "hold connected");
            continue;
        }
        if (frame_track[attacker].tracking && sample->hit_overlap[attacker] != 0u) {
            frame_contact(attacker, defender, sample);
        } else if (frame_watch[attacker].active && !frame_watch[attacker].defender_done) {
            /* A new reaction on the defender outside the tracked move (e.g. a
               wall splat or stage hazard) ends any in-progress advantage watch. */
            if (frame_watch[attacker].kind == 1u &&
                frame_knockdown_reaction(sample->state[defender], sample->move[defender])) {
                frame_set_result(attacker, frame_watch[attacker].move, frame_watch[attacker].seq,
                    RECOMP_FRAME_DATA_KNOCKDOWN, "hit stun ended in a knockdown");
                frame_watch[attacker].active = false;
            } else {
                frame_watch_drop(&frame_watch[attacker], "contact outside a tracked move");
            }
        }
    }

    for (unsigned side = 0u; side < 2u; ++side)
        frame_watch_tick(&frame_watch[side], sample);
}

/* The hooks: a move start sets its side's bit for the next hit pass; a hit
   pass reads the guest state in Sparring/Training after fighter_interaction_resolve;
   battle_fight_state_reset clears tracked state on fight start and Sparring reset.
   Off, online, or outside Sparring, each is only the game's own function. */
static void frame_clear_started(void)
{
    frame_started = 0u;
    memset(frame_started_state, 0, sizeof frame_started_state);
    memset(frame_started_move, 0, sizeof frame_started_move);
    memset(frame_started_record, 0, sizeof frame_started_record);
}

static void frame_move_start(void)
{
    if (!frame_active() || !frame_in_sparring_fight()) {
        sub_0010CCE0();
        return;
    }
    const uint32_t side = *recomp_memory_u32(recomp_runtime.registers.esp + 8u);
    sub_0010CCE0();
    if (side < 2u) {
        const uint32_t stride = FRAME_FIGHTER_STRIDE * side;
        const uint8_t state = *recomp_memory(FRAME_CLASS + stride, 1u);
        const uint16_t move = *recomp_memory_u16(FRAME_MOVE_ID + stride);
        frame_started |= (uint8_t)(1u << side);
        frame_started_state[side] = state;
        frame_started_move[side] = move;
        if (frame_attacking(state)) frame_record(side, move, frame_started_record[side]);
        else memset(frame_started_record[side], 0, sizeof frame_started_record[side]);
    }
}

static void frame_hit_pass(void)
{
    if (!frame_active()) {
        frame_clear_started();
        sub_00107170();
        return;
    }
    if (!frame_in_sparring_fight()) {
        frame_clear_started();
        if (!frame_in_sparring_match()) frame_data_reset();
        sub_00107170();
        return;
    }
    RecompFrameDataSample sample;
    memset(&sample, 0, sizeof sample);
    for (unsigned side = 0u; side < 2u; ++side) {
        const uint32_t stride = FRAME_FIGHTER_STRIDE * side;
        sample.move[side] = *recomp_memory_u16(FRAME_MOVE_ID + stride);
        sample.state[side] = *recomp_memory(FRAME_CLASS + stride, 1u);
        sample.new_motion[side] = *recomp_memory(FRAME_NEW_MOTION + stride, 1u);
        sample.hit_overlap[side] = *recomp_memory(FRAME_HIT_OVERLAP + stride, 1u);
        sample.actionable[side] = *recomp_memory(FRAME_ACTIONABLE + stride, 1u);
        sample.started[side] = (frame_started & (1u << side)) != 0u ? 1u : 0u;
        if (sample.started[side] != 0u) {
            sample.started_state[side] = frame_started_state[side];
            sample.started_move[side] = frame_started_move[side];
            memcpy(sample.started_record[side], frame_started_record[side], sizeof sample.started_record[side]);
        }
        if (frame_attacking(sample.state[side]))
            frame_record(side, sample.move[side], sample.record[side]);
    }
    frame_clear_started();
    sub_00107170();
    recomp_combo_hud_frame_sample(&sample);
}

static void frame_fight_reset(void)
{
    sub_001112E0();
    if (frame_active()) frame_data_reset();
}

const RecompFrameDataMove *recomp_combo_hud_frame_data(unsigned side)
{
    return side < 2u ? &frame_move[side] : NULL;
}

static void frame_data_reset(void)
{
    memset(frame_track, 0, sizeof frame_track);
    memset(frame_move, 0, sizeof frame_move);
    memset(frame_move_seq, 0, sizeof frame_move_seq);
    memset(frame_watch, 0, sizeof frame_watch);
    frame_clock = 0u;
    frame_clear_started();
    frame_last_move[0] = frame_last_move[1] = 0u;
    frame_trace_state[0] = frame_trace_state[1] = 0u;
}

void recomp_combo_hud_set_frame_data(bool on)
{
    if (!on) frame_data_reset();
    frame_data_on = on;
    frame_data_sync();
}

void recomp_combo_hud_set_frame_data_online(bool online)
{
    /* The clock stops online, so nothing tracked before the switch is good after it. */
    if (online != frame_data_online) frame_data_reset();
    frame_data_online = online;
    frame_data_sync();
}

void recomp_combo_hud_frame_data_text(unsigned side, RecompFrameDataText *text)
{
    if (text == NULL) return;
    text->frames[0] = '\0';
    text->outcome[0] = '\0';
    text->value[0] = '\0';
    text->tone = RECOMP_HUD_TEXT_VALUE;
    if (side >= 2u) return;
    const RecompFrameDataMove *move = &frame_move[side];
    if (!move->valid) {
        snprintf(text->frames, sizeof text->frames, "P%u  No Move Yet", side + 1u);
        return;
    }
    snprintf(text->frames, sizeof text->frames, "P%u  Startup %u  Active %u  Recovery %u",
        side + 1u, move->startup, move->active, move->recovery);
    if (move->outcome == RECOMP_FRAME_DATA_NONE) return;
    if (move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN || move->outcome == RECOMP_FRAME_DATA_CRITICAL) {
        snprintf(text->value, sizeof text->value, "%s", move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN ? "KND" : "Cr");
        snprintf(text->outcome, sizeof text->outcome, "On Hit");
        return;
    }
    if (move->advantage > 0) snprintf(text->value, sizeof text->value, "+%d", move->advantage);
    else snprintf(text->value, sizeof text->value, "%d", move->advantage);
    snprintf(text->outcome, sizeof text->outcome, "%s", move->outcome == RECOMP_FRAME_DATA_HIT ? "On Hit" : "On Guard");
    text->tone = move->advantage > 0 ? RECOMP_HUD_TEXT_POSITIVE
        : move->advantage < 0 ? RECOMP_HUD_TEXT_NEGATIVE : RECOMP_HUD_TEXT_VALUE;
}

/* The panel is lettered in the game's own text, as Sparring's info bar is,
   centred in the 640x480 layer just under Sparring's info bar (which ends near
   y 71), clear of the hold-feedback band (344-380) and the game's input display
   along the bottom. Each side is one row: its frames, then its result starting
   in a column a fixed distance along, so the result does not move as it comes
   and goes. */
enum { FRAME_DATA_TOP = 80, FRAME_DATA_GAP = 14 };

static void frame_data_draw(void)
{
    if (!frame_active()) return;
    if (!frame_in_sparring_match()) {
        frame_data_reset();
        return;
    }
    if (!frame_panel_visible()) return;
    if (!frame_move[0].valid && !frame_move[1].valid) return;

    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    const int line = recomp_hud_text_height(style.scale);
    if (line < 0) return; /* the font is not loaded yet */
    /* Cache the fixed column reference widths for the active font metrics. */
    if (!frame_draw_metrics.valid || frame_draw_metrics.line != line || frame_draw_metrics.scale != style.scale) {
        const int ref_frames = recomp_hud_text_width("P1  Startup 99  Active 9  Recovery 99", RECOMP_HUD_TEXT_LABEL, &style);
        const int ref_outcome = recomp_hud_text_width("On Guard -99", RECOMP_HUD_TEXT_LABEL, &style);
        const int ref_space = recomp_hud_text_width(" ", RECOMP_HUD_TEXT_LABEL, &style);
        if (ref_frames < 0 || ref_outcome < 0 || ref_space < 0) return;
        frame_draw_metrics.valid = true;
        frame_draw_metrics.line = line;
        frame_draw_metrics.scale = style.scale;
        frame_draw_metrics.frames_w = ref_frames;
        frame_draw_metrics.outcome_w = ref_outcome;
        frame_draw_metrics.space_w = ref_space;
    }
    int frames_w = frame_draw_metrics.frames_w;
    const int outcome_w = frame_draw_metrics.outcome_w;
    RecompFrameDataText text[2];
    for (unsigned side = 0u; side < 2u; ++side) {
        recomp_combo_hud_frame_data_text(side, &text[side]);
        const int w = recomp_hud_text_width(text[side].frames, RECOMP_HUD_TEXT_LABEL, &style);
        if (w < 0) return;
        if (w > frames_w) frames_w = w;
    }

    int left = (640 - (frames_w + FRAME_DATA_GAP + outcome_w)) / 2;
    if (left < 0) left = 0;
    for (unsigned side = 0u; side < 2u; ++side) {
        const int y = FRAME_DATA_TOP + (line + 2) * (int)side;
        recomp_hud_text_draw(text[side].frames, left, y, RECOMP_HUD_TEXT_LABEL, &style);
        if (text[side].outcome[0] == '\0' && text[side].value[0] == '\0') continue;
        /* The value follows its label by one space, not the widest result's width. */
        const int label_w = recomp_hud_text_width(text[side].outcome, RECOMP_HUD_TEXT_LABEL, &style);
        const int value_w = recomp_hud_text_width(text[side].value, text[side].tone, &style);
        if (label_w < 0 || value_w < 0) continue;
        const int result_w = label_w + frame_draw_metrics.space_w + value_w;
        recomp_hud_text_row(text[side].outcome, text[side].value, left + frames_w + FRAME_DATA_GAP, y,
            result_w, text[side].tone, &style);
    }
}

/* The panel's text callback runs only while the panel is on and offline, so
   an off panel (and online play) leaves the game's list flush alone. */
static void frame_data_sync(void)
{
    if (frame_active()) recomp_hud_text_add_draw(frame_data_draw);
    else recomp_hud_text_remove_draw(frame_data_draw);
}

void recomp_combo_hud_install(void)
{
    enabled = true;
    hud_moved = false;
    memset(latched_damage, 0, sizeof latched_damage);
    memset(latched_hits, 0, sizeof latched_hits);
    memset(single_frames, 0, sizeof single_frames);
    memset(attack_damage, 0, sizeof attack_damage);
    life_entry = game_palette = own_palette = own_colours = 0u;
    own_rgb = 0xffffffffu;
    frame_data_on = false;
    frame_data_online = false;
    frame_next_seq = 0u;
    frame_data_reset();
    memset(&frame_draw_metrics, 0, sizeof frame_draw_metrics);
    const char *trace = getenv("RECOMP_FRAME_DATA_TRACE");
    frame_trace = trace != NULL ? atoi(trace) : 0;
    frame_data_sync();
    damage_label_install();   /* the runner calls this after its asset area is reset */
}

void recomp_combo_hud_set_enabled(bool on)
{
    enabled = on;
    if (!on) hud_moved = false;
}

RecompFunction recomp_combo_hud_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case ATTACK_DAMAGE: return note_attack_damage;
    case POPUPS_FIRST: return popups_first;
    case POPUPS_LAST: return popups_last;
    case SPRITE_DRAW: return sprite_draw;
    case FRAME_MOVE_START: return frame_move_start;
    case FRAME_HIT_PASS: return frame_hit_pass;
    case FRAME_FIGHT_RESET: return frame_fight_reset;
    default: return NULL;
    }
}
