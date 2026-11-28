/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hold_feedback.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* DOA2's four-way holds: the high hold catches both kinds of high attack and
   the low hold both kinds of low attack, while the middle punch and middle
   kick holds split the middle. The rows below are that shape, as the game's
   section 3 hold rows carry it; the classifier must not invent a per-move
   table of its own. */

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    (void)width;
    fprintf(stderr, "unexpected guest access %08x\n", address);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

/* The guest functions and the overlay the resolver wrapper would use. */
void sub_0010FE30(void) {}
float recomp_overlay_text_width(const char *text, float scale) { (void)text; (void)scale; return 0.0f; }
float recomp_overlay_text(float x, float y, float scale, uint32_t argb, const char *text)
{
    (void)x;
    (void)y;
    (void)scale;
    (void)argb;
    (void)text;
    return 0.0f;
}
void recomp_overlay_submit(const RecompD3dPresenterTarget *target, float display_aspect)
{
    (void)target;
    (void)display_aspect;
}
float recomp_overlay_display_aspect(void) { return 4.0f / 3.0f; }

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

int main(void)
{
    /* The attack's level and type pick the hold. */
    expect("high punch", recomp_hold_feedback_expected(0u) == RECOMP_HOLD_HIGH);
    expect("high kick", recomp_hold_feedback_expected(1u) == RECOMP_HOLD_HIGH);
    expect("middle punch", recomp_hold_feedback_expected(2u) == RECOMP_HOLD_MIDDLE_PUNCH);
    expect("middle kick", recomp_hold_feedback_expected(3u) == RECOMP_HOLD_MIDDLE_KICK);
    expect("low punch", recomp_hold_feedback_expected(4u) == RECOMP_HOLD_LOW);
    expect("low kick", recomp_hold_feedback_expected(5u) == RECOMP_HOLD_LOW);
    expect("special move", recomp_hold_feedback_expected(6u) == RECOMP_HOLD_NONE);

    const uint16_t none = 0xffffu;
    /* 0x6d high, 0x6f middle punch, 0x70 middle kick, 0x71 low, as DOA2U's
       section 3 rows are laid out for every character. */
    const uint16_t high[6] = {0x0101u, 0x0102u, none, none, none, none};
    const uint16_t middle_punch[6] = {none, none, 0x0110u, none, none, none};
    const uint16_t middle_kick[6] = {none, none, none, 0x0111u, none, none};
    const uint16_t low[6] = {none, none, none, none, 0x0120u, 0x0121u};

    expect("high catches highs only", recomp_hold_feedback_catches(high, 0u) &&
        recomp_hold_feedback_catches(high, 1u) && !recomp_hold_feedback_catches(high, 2u) &&
        !recomp_hold_feedback_catches(high, 5u));
    expect("middle punch catches middle punches only", recomp_hold_feedback_catches(middle_punch, 2u) &&
        !recomp_hold_feedback_catches(middle_punch, 3u) && !recomp_hold_feedback_catches(middle_punch, 1u));
    expect("middle kick catches middle kicks only", recomp_hold_feedback_catches(middle_kick, 3u) &&
        !recomp_hold_feedback_catches(middle_kick, 2u));
    expect("low catches lows only", recomp_hold_feedback_catches(low, 4u) &&
        recomp_hold_feedback_catches(low, 5u) && !recomp_hold_feedback_catches(low, 0u));
    expect("no category", !recomp_hold_feedback_catches(high, 6u) &&
        !recomp_hold_feedback_catches(high, 0xffu));

    /* A wrong hold misses, and the message names the hold the attack needed. */
    const uint16_t *holds[6] = {high, high, middle_punch, middle_kick, low, low};
    const char *wanted[6] = {"USE HIGH", "USE HIGH", "USE MIDDLE PUNCH", "USE MIDDLE KICK", "USE LOW",
        "USE LOW"};
    for (unsigned category = 0u; category < 6u; ++category) {
        const char *lines[2] = {NULL, NULL};
        expect("a wrong hold is a miss", !recomp_hold_feedback_catches(holds[category == 2u ? 3u : 2u], category));
        expect("a miss says the hold needed", recomp_hold_feedback_message(false, category, 0, lines) &&
            strcmp(lines[0], "HOLD FAILED") == 0 && strcmp(lines[1], wanted[category]) == 0);
        expect("a right hold is a catch", recomp_hold_feedback_catches(holds[category], category));
    }
    const char *lines[2] = {NULL, NULL};
    expect("a special move has no miss text", !recomp_hold_feedback_message(false, 0xffu, 0, lines));

    /* The hold's age at the catch, as the game grades it. */
    expect("late hi counter", recomp_hold_feedback_message(true, 0u, 1, lines) &&
        strcmp(lines[0], "HOLD OK") == 0 && strcmp(lines[1], "LATE - HI COUNTER") == 0);
    expect("late counter", recomp_hold_feedback_message(true, 0u, 2, lines) &&
        strcmp(lines[1], "LATE - COUNTER") == 0);
    expect("early", recomp_hold_feedback_message(true, 0u, 3, lines) && strcmp(lines[1], "EARLY HOLD") == 0);
    expect("unknown grade still says ok", recomp_hold_feedback_message(true, 0u, 0, lines) &&
        strcmp(lines[0], "HOLD OK") == 0 && lines[1] == NULL);

    if (failures == 0) puts("hold feedback tests passed");
    return failures != 0;
}
