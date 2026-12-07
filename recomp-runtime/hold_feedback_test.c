/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hold_feedback.h"
#include "game_hud_text.h"
#include "overlay_hud.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The resolver wrapper reads the game's character data from guest memory; a
   flat fake RAM stands in for it. Holders' catch rows are laid out as the
   game's section 3 carries them, and a character's rows, not a table of
   attack heights, must decide the hold an attack needs. */

enum {
    SIDE_RECORD = 0x0087ae30u,
    SIDE_STRIDE = 0x94u,
    BATTLE_MODE = 0x0087cfa0u,
    CHARACTER_SECTIONS = 0x008a3cf8u,
    HOLD_GRADE = 0x00df38e8u,
    HOLD_RESOLVER = 0x0010fe30u,
    LOCKSTEP_FLAGS = 0x00f0a548u,
    SESSION_PLAYER0_FLAGS = 0x00f09754u,
    SESSION_PLAYER_RECORDS = 0x00f192a8u,
    LOCKSTEP_PLAYER0_SIDE = 0x00f1a1a4u,
    LOCKSTEP_PLAYER_IDS = 0x00f1a190u,
    LOCAL_XUID = 0x00f191f4u,
    RECORDS = 0x00500000u, /* two fake session player records, 0x100 apart */
    STACK = 0x00100000u,
    DATA = 0x00400000u, /* the fake character data */
    NO_CATCH = 0xffffu,
    ATTACK_MOVE = 0x20u,
};

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram; /* NULL: every access goes through recomp_memory */
static uint8_t ram[0x01000000u];
static int guest_calls;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if ((size_t)address + width > sizeof ram) {
        fprintf(stderr, "unexpected guest access %08x\n", address);
        abort();
    }
    return ram + address;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

/* live_session.h: whether a Live fight runs on rollback. */
static bool rollback_active;
bool recomp_live_rollback_active(void) { return rollback_active; }

/* The game's resolver: the test sets what it returns. */
static unsigned game_result;
void sub_0010FE30(void)
{
    ++guest_calls;
    recomp_runtime.registers.eax = 0xabcdef00u | game_result;
}

/* The game-lettering module: the test records what the draw callback asks it to draw. */
static RecompHudTextDrawFn registered;
static int font_loaded = 1;
static struct { char text[32]; int x, y; RecompHudTextTone tone; uint8_t align; float scale; } drawn[3];
static int drawn_lines;
const float recomp_hud_text_scale = 0.9f;
void recomp_hud_text_style(RecompHudTextStyle *style)
{
    memset(style, 0, sizeof *style);
    style->scale = recomp_hud_text_scale;
}
int recomp_hud_text_height(float scale) { return font_loaded ? (int)(scale * 20.0f) : -1; }
bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw)
{
    registered = draw;
    return true;
}
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    if (drawn_lines < 3) {
        snprintf(drawn[drawn_lines].text, sizeof drawn[0].text, "%s", text);
        drawn[drawn_lines].x = x;
        drawn[drawn_lines].y = y;
        drawn[drawn_lines].tone = tone;
        drawn[drawn_lines].align = style->align;
        drawn[drawn_lines].scale = style->scale;
    }
    ++drawn_lines;
    return true;
}

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static void put8(uint32_t address, unsigned value) { *recomp_memory(address, 1u) = (uint8_t)value; }
static void put16(uint32_t address, unsigned value) { memcpy(recomp_memory(address, 2u), &(uint16_t){(uint16_t)value}, 2u); }
static void put32(uint32_t address, uint32_t value) { memcpy(recomp_memory(address, 4u), &value, 4u); }

/* Character data in the fake heap: character n's sections start at
   DATA + 0x10000 n. Section 0 (per-move table, slot at +4 + 8 move) gives
   the hold motions slots 0 to 5 in id order and the attack move slot 2;
   section 2 holds the attack slots (category at +0x18 + 0x24 slot);
   section 3 the six rows of each hold slot. */
static void character(unsigned index, const uint16_t holds[RECOMP_HOLD_MOVES][6], unsigned category)
{
    const uint32_t base = DATA + 0x10000u * index;
    put32(CHARACTER_SECTIONS + 4u * (index * 0x21u + 0u), base);
    put32(CHARACTER_SECTIONS + 4u * (index * 0x21u + 2u), base + 0x1000u);
    put32(CHARACTER_SECTIONS + 4u * (index * 0x21u + 3u), base + 0x2000u);
    for (unsigned hold = 0u; hold < RECOMP_HOLD_MOVES; ++hold) {
        put8(base + 4u + (0x6du + hold) * 8u, hold);
        for (unsigned column = 0u; column < 6u; ++column)
            put16(base + 0x2000u + 2u * (hold * 6u + column), holds[hold][column]);
    }
    put8(base + 4u + ATTACK_MOVE * 8u, 2u);
    put16(base + 0x1000u + 0x18u + 2u * 0x24u, category);
}

#define X NO_CATCH
/* Kasumi: high and low rows catch either punch or kick. */
static const uint16_t kasumi[RECOMP_HOLD_MOVES][6] = {
    {0x16b, 0x16d, X, X, X, X}, {0x16b, 0x16d, X, X, X, X}, {X, X, 0x16f, X, X, X},
    {X, X, X, 0x171, X, X}, {X, X, X, X, 0x173, 0x175}, {X, X, X, X, 0x173, 0x175},
};
/* Tina: her second high and low holds catch only the kick. */
static const uint16_t tina[RECOMP_HOLD_MOVES][6] = {
    {0x18a, 0x18c, X, X, X, X}, {X, 0x18c, X, X, X, X}, {X, X, 0x18e, X, X, X},
    {X, X, X, 0x192, X, X}, {X, X, X, X, 0x198, 0x19a}, {X, X, X, X, X, 0x19a},
};
/* A character whose rows let the middle punch hold catch a low punch and
   leave the low hold without one: a category table cannot know that. */
static const uint16_t odd[RECOMP_HOLD_MOVES][6] = {
    {0x1, 0x2, X, X, X, X}, {X, X, X, X, X, X}, {X, X, 0x3, X, 0x4, X},
    {X, X, X, 0x5, X, X}, {X, X, X, X, X, 0x6}, {X, X, X, X, X, X},
};
#undef X

static RecompFunction resolver;

/* Move 0x6d + hold of P1 (class 5) against P2's attack (class 2, slot active). */
static void fight(unsigned holder_character, unsigned hold, unsigned attacker_character)
{
    memset(ram, 0, sizeof ram);
    put8(BATTLE_MODE, 9u);
    put8(SIDE_RECORD + 0x21u, holder_character);
    put8(SIDE_RECORD + 0x37u, 5u);
    put16(SIDE_RECORD + 0x32u, 0x6du + hold);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x21u, attacker_character);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x37u, 2u);
    put16(SIDE_RECORD + SIDE_STRIDE + 0x32u, ATTACK_MOVE);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    put8(HOLD_GRADE + 1u, 2u);
    recomp_runtime.registers.esp = STACK;
}

static void resolve(unsigned side, unsigned result)
{
    put32(STACK + 4u, side);
    game_result = result;
    resolver();
}

static void draw(void)
{
    drawn_lines = 0;
    if (registered != NULL) registered();
}

static int shows(const char *first, const char *second)
{
    draw();
    return drawn_lines == (second != NULL ? 2 : 1) && strcmp(drawn[0].text, first) == 0 &&
        (second == NULL || strcmp(drawn[1].text, second) == 0);
}

static int shows_nothing(void)
{
    draw();
    return drawn_lines == 0;
}

static void restart(void)
{
    recomp_hold_feedback_install();
    recomp_hold_feedback_set_enabled(true);
}

int main(void)
{
    recomp_hold_feedback_install();
    expect("the draw callback is registered", registered != NULL);
    resolver = recomp_hold_feedback_lookup_manual(HOLD_RESOLVER);
    expect("the resolver is bound", resolver != NULL && recomp_hold_feedback_lookup_manual(0x1234u) == NULL);

    /* The hold an attack needs comes from the holder's rows. */
    expect("kasumi high punch", recomp_hold_feedback_expected(kasumi, 0u) == RECOMP_HOLD_HIGH);
    expect("kasumi high kick", recomp_hold_feedback_expected(kasumi, 1u) == RECOMP_HOLD_HIGH);
    expect("kasumi middle punch", recomp_hold_feedback_expected(kasumi, 2u) == RECOMP_HOLD_MIDDLE_PUNCH);
    expect("kasumi middle kick", recomp_hold_feedback_expected(kasumi, 3u) == RECOMP_HOLD_MIDDLE_KICK);
    expect("kasumi low punch", recomp_hold_feedback_expected(kasumi, 4u) == RECOMP_HOLD_LOW);
    expect("kasumi low kick", recomp_hold_feedback_expected(kasumi, 5u) == RECOMP_HOLD_LOW);
    expect("tina high kick", recomp_hold_feedback_expected(tina, 1u) == RECOMP_HOLD_HIGH);
    expect("tina low kick", recomp_hold_feedback_expected(tina, 5u) == RECOMP_HOLD_LOW);
    expect("rows over height", recomp_hold_feedback_expected(odd, 4u) == RECOMP_HOLD_MIDDLE_PUNCH &&
        recomp_hold_feedback_expected(odd, 5u) == RECOMP_HOLD_LOW);
    expect("a special move", recomp_hold_feedback_expected(kasumi, 6u) == RECOMP_HOLD_NONE &&
        recomp_hold_feedback_expected(kasumi, 0xffu) == RECOMP_HOLD_NONE &&
        recomp_hold_feedback_expected(NULL, 0u) == RECOMP_HOLD_NONE);
    expect("a row with no catch", !recomp_hold_feedback_catches(kasumi[2], 3u) &&
        recomp_hold_feedback_catches(kasumi[2], 2u) && !recomp_hold_feedback_catches(kasumi[2], 0xffu));

    const char *lines[2];
    expect("a miss says the hold needed", recomp_hold_feedback_message(false, RECOMP_HOLD_MIDDLE_KICK, 0, lines) &&
        strcmp(lines[0], "HOLD FAILED") == 0 && strcmp(lines[1], "USE MIDDLE KICK") == 0);
    expect("a miss with no hold shows nothing", !recomp_hold_feedback_message(false, RECOMP_HOLD_NONE, 0, lines));
    expect("late hi counter", recomp_hold_feedback_message(true, 0u, 1, lines) &&
        strcmp(lines[0], "HOLD OK") == 0 && strcmp(lines[1], "LATE - HI COUNTER") == 0);
    expect("late counter", recomp_hold_feedback_message(true, 0u, 2, lines) && strcmp(lines[1], "LATE - COUNTER") == 0);
    expect("early", recomp_hold_feedback_message(true, 0u, 3, lines) && strcmp(lines[1], "EARLY HOLD") == 0);
    expect("unknown grade still says ok", recomp_hold_feedback_message(true, 0u, 0, lines) && lines[1] == NULL);

    /* A wrong hold against a high punch says USE HIGH. */
    fight(1u, 2u, 2u);
    character(1u, kasumi, 0u);
    character(2u, kasumi, 0u);
    restart();
    resolve(0u, 0u);
    expect("a miss says USE HIGH", shows("HOLD FAILED", "USE HIGH"));
    expect("the holder's own resolver ran", guest_calls == 1);
    /* A failed hold is red, centred under the HUD, and its hint sits one line below in the label colour. */
    expect("a failed hold is red and centred", drawn[0].tone == RECOMP_HUD_TEXT_NEGATIVE &&
        drawn[0].align == RECOMP_HUD_TEXT_CENTRE && drawn[0].x == 320 && drawn[0].y == 344);
    expect("the hint is a label below it", drawn[1].tone == RECOMP_HUD_TEXT_LABEL && drawn[1].x == 320 &&
        drawn[1].y > drawn[0].y && drawn[1].y < 380);
    /* While the DOA6 Frame Data bar is visible, hold feedback lifts above it. */
    {
        RecompOverlayFrameData fd;
        memset(&fd, 0, sizeof fd);
        fd.visible = true;
        recomp_overlay_hud_publish_frame_data(&fd);
        expect("lifts above bottom Frame Data bar", shows("HOLD FAILED", "USE HIGH") && drawn[0].y == 286);
        recomp_overlay_hud_publish_frame_data(NULL);
        expect("returns to 344 when Frame Data hides", shows("HOLD FAILED", "USE HIGH") && drawn[0].y == 344);
    }
    font_loaded = 0;
    expect("nothing is drawn before the font loads", shows_nothing());
    font_loaded = 1;

    /* One verdict per attack: the same attack reports once, its end re-arms. */
    resolve(0u, 1u);
    expect("the same attack does not report again", shows("HOLD FAILED", "USE HIGH"));
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(0u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 1u);
    expect("the next attack reports", shows("HOLD OK", "LATE - COUNTER"));
    expect("a caught hold is blue", drawn[0].tone == RECOMP_HUD_TEXT_POSITIVE);

    /* A catch the game's data allows but the game did not start says nothing. */
    fight(1u, 0u, 2u);
    character(1u, kasumi, 0u);
    character(2u, kasumi, 0u);
    restart();
    resolve(0u, 0u);
    expect("a blocked hold says nothing", shows_nothing());

    /* A split character: Tina's rows, then rows no category table matches. */
    fight(1u, 5u, 2u);
    character(1u, tina, 1u);
    character(2u, tina, 1u);
    restart();
    resolve(0u, 0u);
    expect("tina's wrong hold says USE HIGH", shows("HOLD FAILED", "USE HIGH"));
    fight(1u, 3u, 2u);
    character(1u, odd, 4u);
    character(2u, odd, 4u);
    restart();
    resolve(0u, 0u);
    expect("the rows pick the hold, not the height", shows("HOLD FAILED", "USE MIDDLE PUNCH"));

    /* No hit slot, no category: the slot table is not read past its end. */
    fight(1u, 2u, 2u);
    character(1u, kasumi, 0u);
    character(2u, kasumi, 0u);
    put8(DATA + 0x20000u + 4u + ATTACK_MOVE * 8u, 0xffu);
    restart();
    resolve(0u, 0u);
    expect("slot 0xff has no verdict", shows_nothing());
    put32(CHARACTER_SECTIONS + 4u * (2u * 0x21u + 0u), 0u);
    restart();
    resolve(0u, 0u);
    expect("no section 0, no verdict", shows_nothing());

    /* A stale pointer or move at a character data swap must not stop the game. */
    fight(1u, 2u, 2u);
    character(1u, kasumi, 0u);
    character(2u, kasumi, 0u);
    put32(CHARACTER_SECTIONS + 4u * (2u * 0x21u + 2u), 0xdeadbeefu);
    restart();
    resolve(0u, 0u);
    expect("a stale section 2 pointer is ignored", shows_nothing());
    put32(CHARACTER_SECTIONS + 4u * (2u * 0x21u + 2u), DATA + 0x21000u);
    put32(CHARACTER_SECTIONS + 4u * (1u * 0x21u + 3u), 0x10000000u);
    restart();
    resolve(0u, 0u);
    expect("a section 3 pointer outside RAM is ignored", shows_nothing());
    put32(CHARACTER_SECTIONS + 4u * (1u * 0x21u + 3u), DATA + 0x12000u);
    put16(SIDE_RECORD + SIDE_STRIDE + 0x32u, 0xffffu);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x37u, 2u);
    restart();
    resolve(0u, 0u);
    expect("a wild move id is ignored", shows_nothing());
    put8(SIDE_RECORD + 0x21u, 0xffu);
    put16(SIDE_RECORD + SIDE_STRIDE + 0x32u, ATTACK_MOVE);
    restart();
    resolve(0u, 0u);
    expect("a wild character index is ignored", shows_nothing());

    /* Only P1 is judged, only in Sparring, only when on and offline. */
    fight(1u, 2u, 2u);
    character(1u, kasumi, 0u);
    character(2u, kasumi, 0u);
    restart();
    resolve(1u, 0u);
    expect("P2 is not judged", shows_nothing());
    resolve(7u, 0u);
    expect("a wild side is not judged", shows_nothing());
    put8(BATTLE_MODE, 4u);
    resolve(0u, 0u);
    expect("outside Sparring says nothing", shows_nothing());
    put8(BATTLE_MODE, 10u);
    resolve(0u, 0u);
    expect("Sparring training is judged", shows("HOLD FAILED", "USE HIGH"));
    /* Logged on: only a Live fight on rollback, and only the local player's side. */
    put32(SESSION_PLAYER_RECORDS, RECORDS);
    put32(SESSION_PLAYER_RECORDS + 4u, RECORDS + 0x100u);
    put8(RECORDS + 0x2cu, 1u); /* session player 0 is local; player 0 plays side 0 */
    recomp_hold_feedback_set_online(true);
    expect("online shows nothing", shows_nothing());
    resolve(0u, 0u);
    expect("online outside a rollback fight judges nothing", shows_nothing());
    rollback_active = true;
    put8(BATTLE_MODE, 4u);
    resolve(0u, 0u);
    expect("a Live fight judges the local side", shows("HOLD FAILED", "USE HIGH"));
    rollback_active = false;
    expect("the fight's end clears it", shows_nothing());
    rollback_active = true;
    put8(SESSION_PLAYER0_FLAGS, 8u); /* player 0 plays side 1: the local side is 1 */
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(1u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("the opponent's holds are not judged", shows_nothing());
    /* Session player 1 is local and player 0 plays side 1: the local side is 0. */
    put8(RECORDS + 0x2cu, 0u);
    put8(RECORDS + 0x100u + 0x2cu, 1u);
    resolve(0u, 0u);
    expect("session player 1 local judges its side", shows("HOLD FAILED", "USE HIGH"));
    put8(SESSION_PLAYER0_FLAGS, 0u);
    put8(RECORDS + 0x100u + 0x2cu, 0u);
    rollback_active = false;
    resolve(0u, 0u);
    expect("the message goes between fights", shows_nothing());
    rollback_active = true;
    resolve(0u, 0u);
    expect("a spectator judges nothing", shows_nothing());
    /* An unset record pointer is no record: guest 0x2c is not read as one. */
    put32(SESSION_PLAYER_RECORDS, 0u);
    put8(0x2cu, 1u);
    resolve(0u, 0u);
    expect("an unset record is not local", shows_nothing());
    put8(0x2cu, 0u);
    put32(SESSION_PLAYER_RECORDS, RECORDS);
    /* The lockstep's copy: the local XUID is player 1's, and player 0 plays side 1. */
    put8(LOCKSTEP_FLAGS, 1u);
    put32(LOCKSTEP_PLAYER0_SIDE, 1u);
    put32(LOCKSTEP_PLAYER_IDS + 8u, 0x1234u);
    put32(LOCAL_XUID, 0x1234u);
    resolve(0u, 0u);
    expect("the lockstep names the local side", shows("HOLD FAILED", "USE HIGH"));
    /* An unset local XUID matches no lockstep player, not player 0's unset id. */
    put32(LOCKSTEP_PLAYER_IDS + 8u, 0u);
    put32(LOCAL_XUID, 0u);
    put32(LOCKSTEP_PLAYER0_SIDE, 0u); /* a match with player 0 would judge side 0 */
    rollback_active = false;
    resolve(0u, 0u);
    rollback_active = true;
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(0u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("a zero XUID judges nothing", shows_nothing());
    put32(LOCKSTEP_PLAYER_IDS + 8u, 0x1234u);
    put32(LOCAL_XUID, 0x1234u);
    put32(LOCKSTEP_PLAYER0_SIDE, 1u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(0u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("the lockstep side again", shows("HOLD FAILED", "USE HIGH"));
    /* A rollback rewinds the message with the fight, so a frame run again judges once. */
    unsigned char saved[64];
    expect("the state fits", recomp_hold_feedback_state_size() <= sizeof saved);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    for (int frame = 0; frame < 120; ++frame) resolve(0u, 0u);
    expect("the message ran out", shows_nothing());
    recomp_hold_feedback_state_save(saved);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("a new attack is judged", shows("HOLD FAILED", "USE HIGH"));
    recomp_hold_feedback_state_restore(saved);
    expect("a rewind takes it back", shows_nothing());
    resolve(0u, 0u);
    expect("the frame run again judges the same attack once", shows("HOLD FAILED", "USE HIGH"));
    rollback_active = false;
    put8(LOCKSTEP_FLAGS, 0u);
    put8(BATTLE_MODE, 10u);
    recomp_hold_feedback_set_online(false);
    resolve(0u, 0u);
    expect("offline judges again", shows("HOLD FAILED", "USE HIGH"));
    recomp_hold_feedback_set_enabled(false);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(0u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("off says nothing", shows_nothing());

    /* The message lasts 120 game frames, not presents, and ends with Sparring. */
    recomp_hold_feedback_set_enabled(true);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    resolve(0u, 0u);
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    for (int present = 0; present < 500; ++present) draw();
    expect("presents do not age the message", shows("HOLD FAILED", "USE HIGH"));
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 0u);
    for (int frame = 0; frame < 119; ++frame) resolve(0u, 0u);
    expect("it lasts 120 game frames", shows("HOLD FAILED", "USE HIGH"));
    resolve(0u, 0u);
    expect("and then goes", shows_nothing());
    put8(SIDE_RECORD + SIDE_STRIDE + 0x4du, 1u);
    resolve(0u, 0u);
    expect("a new verdict shows", shows("HOLD FAILED", "USE HIGH"));
    put8(BATTLE_MODE, 0u);
    expect("leaving Sparring clears it", shows_nothing());
    put8(BATTLE_MODE, 9u);
    expect("and it stays cleared", shows_nothing());

    if (failures == 0) puts("hold feedback tests passed");
    return failures == 0 ? 0 : 1;
}
