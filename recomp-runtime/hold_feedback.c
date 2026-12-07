/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hold_feedback.h"
#include "game_hud_text.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "overlay_hud.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sparring's COM ACTION presets and the game's own hold resolver. Per side s
   the fight record is at 0x87ae30 + 0x94 s (+0x21 character data index,
   +0x32 move id, +0x36 paired partner flag, +0x37 motion class, +0x4d the
   attack's active hit slot). g_character_data_sections (0x8a3cf8) holds 0x21
   section pointers per character; section 0 is the per-move table (8 bytes a
   move, its hit-slot byte at +4), section 2 the hit slots (0x24 bytes each,
   attack category as a u16 at +0x18) and section 3 the hold catch rows.

   fighter_hold_catch_lookup (0x10f4d0) reads the attacker's category and
   fighter_hold_reversal_row_entry (0x109d80) looks it up in the holder's row
   for the current hold motion: cat + slot * 6, 0xffff meaning no catch. The
   hold motions are 0x6d to 0x72 (the game's own range test): by the rows
   they catch, 0x6d and 0x6e are the high hold, 0x6f the middle punch hold,
   0x70 the middle kick hold and 0x71 and 0x72 the low hold. A character's
   rows differ (Tina's 0x6e and 0x72 catch only the kick), so the hold an
   attack needs is the first of them whose row catches its category.
   fighter_hold_reversal_try (0x10fe30) is cdecl with the side at esp+4,
   runs once a frame for each side from fighter_interaction_resolve and
   returns 1 in al when the hold starts a reversal. fighter_hold_timing_grade (0x109b10)
   grades the hold's age at the catch: under 4 frames 1 (late, 1.5x damage),
   over 10 frames 3 (early, 1x), else 2 (1.25x); the grade lands in
   g_hold_timing_grade (0xdf38e8) for the attacker.

   Over a Live fight the local player's side is judged, as fight_hud_draw_side
   (0xb36a0) finds it: online_get_player0_side (0x299fa0) ^
   online_get_local_player_slot (0x298f70) ^ 1. Both read the lockstep's copy
   while g_online_lockstep_flags (0xf0a548) bit 0 is set, else the session's:
   player 0's side is bit 3 of 0xf09754, and the local slot is 1 when session
   player 0's record (pointer at 0xf192a8) has its local byte at +0x2c set, 0
   for player 1's (0xf192ac). */
enum {
    SIDE_RECORD = 0x0087ae30u,       /* g_match_side_setup */
    SIDE_STRIDE = 0x94u,
    CHARACTER_INDEX = 0x21u,
    MOVE_ID = 0x32u,
    PAIRED_PARTNER = 0x36u,
    MOTION_CLASS = 0x37u,
    ATTACK_ACTIVE = 0x4du,
    BATTLE_MODE = 0x0087cfa0u,
    CHARACTER_SECTIONS = 0x008a3cf8u, /* g_character_data_sections */
    SECTIONS_PER_CHARACTER = 0x21u,
    HOLD_GRADE = 0x00df38e8u,        /* g_hold_timing_grade, per side */
    HOLD_RESOLVER = 0x0010fe30u,     /* fighter_hold_reversal_try */
    HOLD_FIRST = 0x6du,
    HOLD_LAST = 0x72u,
    NO_CATCH = 0xffffu,
    NO_CATEGORY = 0xffu,
    NO_SLOT = 0xffu,
    MOVE_LIMIT = 0x400u,             /* shortcut: no table size is known, a move id past this is stale */
    SHOW_FRAMES = 120u,
    SPARRING = 9u,
    SPARRING_TRAINING = 10u,
    LOCKSTEP_FLAGS = 0x00f0a548u,    /* g_online_lockstep_flags */
    SESSION_PLAYER0_FLAGS = 0x00f09754u,
    SESSION_PLAYER_RECORDS = 0x00f192a8u, /* g_session_player_record_ptrs */
    SESSION_PLAYER_LOCAL = 0x2cu,
    LOCKSTEP_PLAYER0_SIDE = 0x00f1a1a4u, /* g_lockstep_player0_side */
    LOCKSTEP_PLAYER_IDS = 0x00f1a190u, /* g_lockstep_player0_id, then player 1's: 8 bytes each */
    LOCAL_XUID = 0x00f191f4u,         /* g_local_xuid */
    NO_SIDE = 0xffu,
};
/* The message sits in 640x480 overlay pixels, centred, from y 344 down when
   Frame Data is off, and lifted to y 286 when the DOA6 bottom Skill Info bar
   is visible so the two never overlap. */
enum { CENTRE_X = 320, LINE_Y = 344, LINE_Y_ABOVE_FRAME_DATA = 286 };
static const float TEXT_SCALE = 1.1f;

extern void sub_0010FE30(void);

/* The hold each of the six hold motions is, in id order. */
static const unsigned char hold_kind[RECOMP_HOLD_MOVES] = {
    RECOMP_HOLD_HIGH, RECOMP_HOLD_HIGH, RECOMP_HOLD_MIDDLE_PUNCH,
    RECOMP_HOLD_MIDDLE_KICK, RECOMP_HOLD_LOW, RECOMP_HOLD_LOW,
};

/* The attempt the fight resolver is looking at this frame; the message it
   left behind is what the overlay shows. A rollback rewinds it with the fight
   (recomp_hold_feedback_state_save), so a frame run again judges once. */
typedef struct HoldMessage {
    bool judged;          /* the current attack already got its verdict */
    bool caught;
    unsigned expected;
    int grade;
    unsigned frames;      /* game frames the message has left */
} HoldMessage;

static struct {
    bool enabled;
    bool online;          /* logged on to DOA ONLINE: only over a rollback fight */
    HoldMessage message;
} state;

static bool trace(void)
{
    static int on = -1;
    if (on < 0) on = getenv("RECOMP_HOLD_FEEDBACK_TRACE") != NULL;
    return on != 0;
}

/* The character data is read through pointers the game can swap between
   matches, and recomp_memory stops the game on a bad address: anything
   outside guest RAM reads as the fallback. */
static bool in_ram(uint32_t address, uint32_t width)
{
    const uint32_t window = address & ~(RECOMP_XBOX_RAM_SIZE - 1u);
    const uint32_t offset = address & (RECOMP_XBOX_RAM_SIZE - 1u);
    return address != 0u && width <= RECOMP_XBOX_RAM_SIZE - offset &&
        (window == 0u || window == RECOMP_XBOX_CACHED_ALIAS || window == RECOMP_XBOX_PHYSICAL_ALIAS);
}

static unsigned peek8(uint32_t address, unsigned fallback)
{
    return in_ram(address, 1u) ? *recomp_memory(address, 1u) : fallback;
}

static unsigned peek16(uint32_t address, unsigned fallback)
{
    return in_ram(address, 2u) ? *recomp_memory_u16(address) : fallback;
}

static uint32_t peek32(uint32_t address, uint32_t fallback)
{
    return in_ram(address, 4u) ? *recomp_memory_u32(address) : fallback;
}

static unsigned character_index(unsigned side)
{
    return peek8(SIDE_RECORD + SIDE_STRIDE * side + CHARACTER_INDEX, 0u);
}

/* A section pointer, or 0 when the game has none or a stale one. */
static uint32_t character_section(unsigned character, unsigned section)
{
    const uint32_t pointer =
        peek32(CHARACTER_SECTIONS + 4u * (character * SECTIONS_PER_CHARACTER + section), 0u);
    return in_ram(pointer, 1u) ? pointer : 0u;
}

static unsigned fighter_move(unsigned side)
{
    return peek16(SIDE_RECORD + SIDE_STRIDE * side + MOVE_ID, 0xffffu);
}

static unsigned fighter_class(unsigned side)
{
    return peek8(SIDE_RECORD + SIDE_STRIDE * side + MOTION_CLASS, 0xffu);
}

static bool fighter_paired(unsigned side)
{
    return peek8(SIDE_RECORD + SIDE_STRIDE * side + PAIRED_PARTNER, 0u) == 1u;
}

static bool attack_active(unsigned side)
{
    return peek8(SIDE_RECORD + SIDE_STRIDE * side + ATTACK_ACTIVE, 0u) == 1u;
}

// As fighter_motion_hit_slot (0x108c00): a paired side's move belongs to its partner.
static unsigned hit_slot(unsigned side, unsigned move)
{
    const unsigned data_side = fighter_paired(side) ? side ^ 1u : side;
    const uint32_t section0 = move < MOVE_LIMIT ? character_section(character_index(data_side), 0u) : 0u;
    return section0 != 0u ? peek8(section0 + 4u + move * 8u, NO_SLOT) : NO_SLOT;
}

// The attack category of the move side is in: the attacker's section 2 at its hit slot.
static unsigned attack_category(unsigned side)
{
    const uint32_t section2 = character_section(character_index(side), 2u);
    const unsigned slot = hit_slot(side, fighter_move(side));
    if (section2 == 0u || slot == NO_SLOT) return NO_CATEGORY;
    return peek16(section2 + 0x18u + slot * 0x24u, NO_CATEGORY);
}

// The six catch-row entries of a hold motion, as fighter_hold_reversal_row_entry reads them.
static bool hold_rows(unsigned side, unsigned move, uint16_t rows[6])
{
    const uint32_t section3 = character_section(character_index(side), 3u);
    const unsigned slot = hit_slot(side, move);
    if (section3 == 0u || slot == NO_SLOT) return false;
    for (unsigned category = 0u; category < 6u; ++category)
        rows[category] = (uint16_t)peek16(section3 + 2u * (category + slot * 6u), NO_CATCH);
    return true;
}

static bool hold_table(unsigned side, uint16_t holds[RECOMP_HOLD_MOVES][6])
{
    for (unsigned hold = 0u; hold < RECOMP_HOLD_MOVES; ++hold)
        if (!hold_rows(side, HOLD_FIRST + hold, holds[hold])) return false;
    return true;
}

bool recomp_hold_feedback_catches(const uint16_t rows[6], unsigned category)
{
    return rows != NULL && category < 6u && rows[category] != NO_CATCH;
}

unsigned recomp_hold_feedback_expected(const uint16_t holds[RECOMP_HOLD_MOVES][6], unsigned category)
{
    if (holds == NULL) return RECOMP_HOLD_NONE;
    for (unsigned hold = 0u; hold < RECOMP_HOLD_MOVES; ++hold)
        if (recomp_hold_feedback_catches(holds[hold], category)) return hold_kind[hold];
    return RECOMP_HOLD_NONE;
}

static const char *expected_text(unsigned expected)
{
    switch (expected) {
    case RECOMP_HOLD_HIGH: return "USE HIGH";
    case RECOMP_HOLD_MIDDLE_PUNCH: return "USE MIDDLE PUNCH";
    case RECOMP_HOLD_MIDDLE_KICK: return "USE MIDDLE KICK";
    case RECOMP_HOLD_LOW: return "USE LOW";
    default: return NULL;
    }
}

bool recomp_hold_feedback_message(bool caught, unsigned expected, int grade, const char *lines[2])
{
    if (lines == NULL) return false;
    if (caught) {
        lines[0] = "HOLD OK";
        switch (grade) {
        case 1: lines[1] = "LATE - HI COUNTER"; break;
        case 2: lines[1] = "LATE - COUNTER"; break;
        case 3: lines[1] = "EARLY HOLD"; break;
        default: lines[1] = NULL; break;
        }
        return true;
    }
    const char *text = expected_text(expected);
    if (text == NULL) return false;
    lines[0] = "HOLD FAILED";
    lines[1] = text;
    return true;
}

/* A hold attempt is judged only while an attack is active against it, so a
   hold that swings at nothing says nothing. The attack's own active window
   gives one verdict: the same attack cannot report again until it ends. */
static bool hold_attempt(unsigned side, unsigned *category, uint32_t *move)
{
    const unsigned other = side ^ 1u;
    const unsigned motion = fighter_class(side);
    *move = fighter_move(side);
    if (motion != 5u || *move < HOLD_FIRST || *move > HOLD_LAST) return false;
    if (fighter_class(other) != 2u && fighter_class(other) != 3u) return false;
    if (!attack_active(other)) return false;
    *category = attack_category(other);
    return *category < 6u;
}

static bool sparring(void)
{
    const unsigned mode = peek8(BATTLE_MODE, 0u);
    return mode == SPARRING || mode == SPARRING_TRAINING;
}

/* Offline, Sparring and its Training; logged on, a Live fight on rollback.
   A fight the game keeps on its own lockstep shows nothing. */
static bool shown(void)
{
    return state.online ? recomp_live_rollback_active() : sparring();
}

/* An unset (zero) local XUID matches no lockstep player. */
static bool local_xuid_is(uint32_t id)
{
    static const uint8_t none[8];
    const uint8_t *local = recomp_memory(LOCAL_XUID, 8u);
    return memcmp(local, none, sizeof none) != 0 && memcmp(local, recomp_memory(id, 8u), 8u) == 0;
}

/* A session player's local byte; an unset or stale record pointer is not local. */
static bool session_player_local(unsigned player)
{
    const uint32_t record = peek32(SESSION_PLAYER_RECORDS + 4u * player, 0u);
    return in_ram(record, SESSION_PLAYER_LOCAL + 1u) && peek8(record + SESSION_PLAYER_LOCAL, 0u) != 0u;
}

/* The side whose holds are judged: P1 offline, where the other side may be
   the CPU, and the local player's side online (see the top comment). */
static unsigned judged_side(void)
{
    if (!state.online) return 0u;
    unsigned player0_side, slot;
    if ((peek8(LOCKSTEP_FLAGS, 0u) & 1u) != 0u) {
        player0_side = peek32(LOCKSTEP_PLAYER0_SIDE, 0u) & 1u;
        if (local_xuid_is(LOCKSTEP_PLAYER_IDS)) slot = 1u;
        else if (local_xuid_is(LOCKSTEP_PLAYER_IDS + 8u)) slot = 0u;
        else return NO_SIDE;
    } else {
        player0_side = (peek8(SESSION_PLAYER0_FLAGS, 0u) >> 3) & 1u;
        if (session_player_local(0u)) slot = 1u;
        else if (session_player_local(1u)) slot = 0u;
        else return NO_SIDE; /* a spectator */
    }
    return player0_side ^ slot ^ 1u;
}

static void reset_message(void)
{
    state.message.frames = 0u;
    state.message.judged = false;
}

/* One side's holds are judged (judged_side): the message has one place on
   screen. The resolver runs once a game frame for each side, so the judged
   side's call also counts the message's frames down. */
static void hold_reversal_try(void)
{
    const unsigned side = *recomp_memory_u32(recomp_runtime.registers.esp + 4u) & 0xffu;
    /* Outside Sparring or the Live fight the message goes, and no fighter data is read. */
    if (!state.enabled || !shown()) {
        reset_message();
        sub_0010FE30();
        return;
    }
    if (side != judged_side()) {
        sub_0010FE30();
        return;
    }
    if (state.message.frames != 0u) --state.message.frames;
    unsigned category = NO_CATEGORY;
    uint32_t move = 0u;
    const bool attempt = hold_attempt(side, &category, &move);
    sub_0010FE30();
    if (!attempt) {
        state.message.judged = false;
        return;
    }
    if (state.message.judged) return; /* this attack's verdict already showed */
    state.message.judged = true;
    const bool caught = (recomp_runtime.registers.eax & 0xffu) == 1u;
    uint16_t holds[RECOMP_HOLD_MOVES][6];
    if (!hold_table(side, holds)) return;
    int grade = 0;
    if (caught) {
        grade = (int)peek8(HOLD_GRADE + (side ^ 1u), 0u);
        if (grade < 1 || grade > 3) grade = 0;
    } else if (recomp_hold_feedback_catches(holds[move - HOLD_FIRST], category)) {
        /* The hold's data says it catches, but the game did not start it:
           another rule stopped it, so no wrong-hold message. */
        if (trace()) fprintf(stderr, "recomp hold feedback: blocked move 0x%02x cat %u\n", (unsigned)move, category);
        return;
    }
    state.message.caught = caught;
    state.message.expected = recomp_hold_feedback_expected(holds, category);
    state.message.grade = grade;
    state.message.frames = SHOW_FRAMES;
    if (trace()) {
        fprintf(stderr, "recomp hold feedback: %s move 0x%02x cat %u expected %u grade %d\n",
            caught ? "caught" : "missed", (unsigned)move, category, state.message.expected, grade);
        for (unsigned hold = 0u; hold < RECOMP_HOLD_MOVES; ++hold)
            fprintf(stderr, "recomp hold feedback: hold 0x%02x rows %04x %04x %04x %04x %04x %04x\n",
                HOLD_FIRST + hold, holds[hold][0], holds[hold][1], holds[hold][2], holds[hold][3],
                holds[hold][4], holds[hold][5]);
    }
}

/* The module's draw callback, once per presented frame just before the game's own 2D flush. */
static void draw_message(void)
{
    if (!state.enabled || state.message.frames == 0u) return;
    /* The resolver counts the frames down; leaving Sparring or the Live fight ends the message. */
    const char *lines[2] = {NULL, NULL};
    if (!shown() || !recomp_hold_feedback_message(state.message.caught, state.message.expected, state.message.grade, lines)) {
        state.message.frames = 0u;
        return;
    }
    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    style.scale = TEXT_SCALE;
    style.align = RECOMP_HUD_TEXT_CENTRE;
    const int step = recomp_hud_text_height(style.scale);
    if (step < 0) return; /* the game's font is not loaded yet */
    const int y = recomp_overlay_hud_frame_data_visible() ? LINE_Y_ABOVE_FRAME_DATA : LINE_Y;
    (void)recomp_hud_text_draw(lines[0], CENTRE_X, y,
        state.message.caught ? RECOMP_HUD_TEXT_POSITIVE : RECOMP_HUD_TEXT_NEGATIVE, &style);
    if (lines[1] != NULL) (void)recomp_hud_text_draw(lines[1], CENTRE_X, y + step, RECOMP_HUD_TEXT_LABEL, &style);
}

void recomp_hold_feedback_install(void)
{
    state.enabled = false;
    state.online = false;
    reset_message();
    (void)recomp_hud_text_add_draw(draw_message);
}

void recomp_hold_feedback_set_enabled(bool on)
{
    state.enabled = on;
    if (!on) reset_message();
}

void recomp_hold_feedback_set_online(bool online)
{
    state.online = online;
    if (online) reset_message();
}

size_t recomp_hold_feedback_state_size(void) { return sizeof(HoldMessage); }
void recomp_hold_feedback_state_save(void *saved) { memcpy(saved, &state.message, sizeof state.message); }
void recomp_hold_feedback_state_restore(const void *saved) { memcpy(&state.message, saved, sizeof state.message); }

RecompFunction recomp_hold_feedback_lookup_manual(uint32_t guest_address)
{
    return guest_address == HOLD_RESOLVER ? hold_reversal_try : NULL;
}
