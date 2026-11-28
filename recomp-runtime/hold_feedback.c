/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hold_feedback.h"
#include "kernel_abi.h"
#include "overlay.h"

#include <stdio.h>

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
   four-way holds are that data's shape: high and low rows catch either punch
   or kick, the middle rows split. fighter_hold_reversal_try (0x10fe30) runs
   once a frame for each side from fighter_interaction_resolve and returns 1
   when the hold starts a reversal. fighter_hold_timing_grade (0x109b10)
   grades the hold's age at the catch: under 4 frames 1 (late, 1.5x damage),
   over 10 frames 3 (early, 1x), else 2 (1.25x); the grade lands in
   g_hold_timing_grade (0xdf38e8) for the attacker. */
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
    SHOW_FRAMES = 120u,
    SPARRING = 9u,
    SPARRING_TRAINING = 10u,
};
enum { CENTRE_X = 320, LINE_Y = 344, LINE_STEP = 24, SCALE = 2 };

extern void sub_0010FE30(void);

/* The attempt the fight resolver is looking at this frame; the message it
   left behind is what the overlay shows. */
static struct {
    bool enabled;
    bool online;          /* logged on to DOA ONLINE: no feedback */
    bool overlap[2];      /* the current attack already got its verdict */
    bool rows_logged;
    bool caught;
    unsigned category;
    int grade;
    unsigned frames;
} state;

static uint32_t u16(uint32_t address) { return *recomp_memory_u16(address); }

static unsigned character_index(unsigned side)
{
    return *recomp_memory(SIDE_RECORD + SIDE_STRIDE * side + CHARACTER_INDEX, 1u);
}

static uint32_t character_section(unsigned character, unsigned section)
{
    return *recomp_memory_u32(CHARACTER_SECTIONS + 4u * (character * SECTIONS_PER_CHARACTER + section));
}

static unsigned fighter_move(unsigned side)
{
    return (unsigned)u16(SIDE_RECORD + SIDE_STRIDE * side + MOVE_ID);
}

static unsigned fighter_class(unsigned side)
{
    return *recomp_memory(SIDE_RECORD + SIDE_STRIDE * side + MOTION_CLASS, 1u);
}

static bool fighter_paired(unsigned side)
{
    return *recomp_memory(SIDE_RECORD + SIDE_STRIDE * side + PAIRED_PARTNER, 1u) == 1u;
}

static bool attack_active(unsigned side)
{
    return *recomp_memory(SIDE_RECORD + SIDE_STRIDE * side + ATTACK_ACTIVE, 1u) == 1u;
}

// As fighter_motion_hit_slot (0x108c00): a paired side's move belongs to its partner.
static unsigned hit_slot(unsigned side)
{
    const unsigned data_side = fighter_paired(side) ? side ^ 1u : side;
    const uint32_t section0 = character_section(character_index(data_side), 0u);
    return section0 != 0u ? *recomp_memory(section0 + 4u + fighter_move(side) * 8u, 1u) : 0xffu;
}

// The attack category of the move side is in: the attacker's section 2 at its hit slot.
static unsigned attack_category(unsigned side)
{
    const uint32_t section2 = character_section(character_index(side), 2u);
    if (section2 == 0u) return 0xffu;
    return (unsigned)u16(section2 + 0x18u + hit_slot(side) * 0x24u);
}

// The six catch-row entries of a hold motion, as fighter_hold_reversal_row_entry reads them.
static bool hold_rows(unsigned side, unsigned move, uint16_t rows[6])
{
    const unsigned data_side = fighter_paired(side) ? side ^ 1u : side;
    const uint32_t section0 = character_section(character_index(data_side), 0u);
    const uint32_t section3 = character_section(character_index(side), 3u);
    if (section0 == 0u || section3 == 0u) return false;
    const unsigned slot = *recomp_memory(section0 + 4u + move * 8u, 1u);
    for (unsigned category = 0u; category < 6u; ++category)
        rows[category] = (uint16_t)u16(section3 + 2u * (category + slot * 6u));
    return true;
}

unsigned recomp_hold_feedback_expected(unsigned category)
{
    switch (category) {
    case 0u:
    case 1u: return RECOMP_HOLD_HIGH;
    case 2u: return RECOMP_HOLD_MIDDLE_PUNCH;
    case 3u: return RECOMP_HOLD_MIDDLE_KICK;
    case 4u:
    case 5u: return RECOMP_HOLD_LOW;
    default: return RECOMP_HOLD_NONE;
    }
}

bool recomp_hold_feedback_catches(const uint16_t rows[6], unsigned category)
{
    return rows != NULL && category < 6u && rows[category] != NO_CATCH;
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

bool recomp_hold_feedback_message(bool caught, unsigned category, int grade, const char *lines[2])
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
    const char *text = expected_text(recomp_hold_feedback_expected(category));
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
    const unsigned mode = *recomp_memory(BATTLE_MODE, 1u);
    return mode == SPARRING || mode == SPARRING_TRAINING;
}

static void log_rows(unsigned side)
{
    if (state.rows_logged) return;
    state.rows_logged = true;
    for (unsigned move = HOLD_FIRST; move <= HOLD_LAST; ++move) {
        uint16_t rows[6];
        if (!hold_rows(side, move, rows)) {
            fprintf(stderr, "recomp hold feedback: hold 0x%02x has no data yet\n", move);
            break;
        }
        fprintf(stderr, "recomp hold feedback: hold 0x%02x rows hiP %04x hiK %04x midP %04x midK %04x "
            "lowP %04x lowK %04x\n", move, rows[0], rows[1], rows[2], rows[3], rows[4], rows[5]);
    }
}

static void hold_reversal_try(void)
{
    const unsigned side = *recomp_memory_u32(recomp_runtime.registers.esp + 4u) & 0xffu;
    if (side > 1u) {
        sub_0010FE30();
        return;
    }
    unsigned category = 0xffu;
    uint32_t move = 0u;
    const bool judged = side == 0u && state.enabled && !state.online && sparring() &&
        hold_attempt(side, &category, &move);
    if (judged) log_rows(side);
    sub_0010FE30();
    if (!judged) {
        state.overlap[side] = false;
        return;
    }
    if (state.overlap[side]) return; /* this attack's verdict already showed */
    state.overlap[side] = true;
    const bool caught = (recomp_runtime.registers.eax & 0xffu) == 1u;
    uint16_t rows[6];
    const bool row_catches = hold_rows(side, move, rows) && recomp_hold_feedback_catches(rows, category);
    int grade = 0;
    if (caught) {
        grade = (int)*recomp_memory(HOLD_GRADE + (side ^ 1u), 1u);
        if (grade < 1 || grade > 3) grade = 0;
    } else if (row_catches) {
        /* The hold's data says it catches, but the game did not start it:
           another rule stopped it, so no wrong-hold message. */
        fprintf(stderr, "recomp hold feedback: blocked move 0x%02x cat %u\n", move, category);
        return;
    }
    state.caught = caught;
    state.category = category;
    state.grade = grade;
    state.frames = SHOW_FRAMES;
    fprintf(stderr, "recomp hold feedback: %s move 0x%02x cat %u expected %u row_catches %d grade %d\n",
        caught ? "caught" : "missed", move, category, recomp_hold_feedback_expected(category), row_catches, grade);
}

void recomp_hold_feedback_install(void)
{
    state.enabled = false;
    state.online = false;
    state.overlap[0] = state.overlap[1] = false;
    state.rows_logged = false;
    state.frames = 0u;
}

void recomp_hold_feedback_set_enabled(bool on)
{
    state.enabled = on;
    if (!on) {
        state.frames = 0u;
        state.overlap[0] = state.overlap[1] = false;
    }
}

void recomp_hold_feedback_set_online(bool online)
{
    state.online = online;
    if (online) {
        state.frames = 0u;
        state.overlap[0] = state.overlap[1] = false;
    }
}

void recomp_hold_feedback_overlay(const RecompD3dPresenterTarget *target)
{
    if (!state.enabled || state.online || state.frames == 0u) return;
    const char *lines[2] = {NULL, NULL};
    if (!recomp_hold_feedback_message(state.caught, state.category, state.grade, lines)) {
        state.frames = 0u;
        return;
    }
    /* Bottom centre, under Sparring's own HUD and clear of the life bars,
       combo counter, popups and the frame rate readout. */
    for (unsigned line = 0u; line < 2u && lines[line] != NULL; ++line) {
        const float scale = (float)SCALE;
        const float width = recomp_overlay_text_width(lines[line], scale);
        recomp_overlay_text((float)CENTRE_X - width / 2.0f, (float)(LINE_Y + LINE_STEP * line), scale,
            line != 0u ? 0xffe8e8e8u : state.caught ? 0xff60ff60u : 0xffff6060u, lines[line]);
    }
    recomp_overlay_submit(target, recomp_overlay_display_aspect());
    --state.frames;
}

RecompFunction recomp_hold_feedback_lookup_manual(uint32_t guest_address)
{
    return guest_address == HOLD_RESOLVER ? hold_reversal_try : NULL;
}
