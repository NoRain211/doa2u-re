/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_HOLD_FEEDBACK_H
#define DOA2U_RECOMP_HOLD_FEEDBACK_H

#include "d3d_presenter.h"
#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sparring's hold feedback: after P1 tries a hold, says whether it caught the
   attack and, on a miss, which hold the incoming attack needed. The game's
   six hold motions (0x6d to 0x72) are four holds, and the character data's
   catch rows say which of them catches an attack category (0 and 1 high
   punch and kick, 2 middle punch, 3 middle kick, 4 and 5 low punch and
   kick), so the hold the attack needs comes from the holder's own rows. */
enum {
    RECOMP_HOLD_NONE = 0,
    RECOMP_HOLD_HIGH,
    RECOMP_HOLD_MIDDLE_PUNCH,
    RECOMP_HOLD_MIDDLE_KICK,
    RECOMP_HOLD_LOW,
};

#define RECOMP_HOLD_MOVES 6u
/* The hold an attack category needs given the six hold motions' catch rows
   (0x6d first), or RECOMP_HOLD_NONE when no row catches it. */
unsigned recomp_hold_feedback_expected(const uint16_t holds[RECOMP_HOLD_MOVES][6], unsigned category);
/* The game's catch row for one hold: false when its entry for the attack
   category is the "no catch" word, as fighter_hold_reversal_row_entry reads it. */
bool recomp_hold_feedback_catches(const uint16_t rows[6], unsigned category);
/* The two lines of an outcome, or false when the outcome shows nothing. */
bool recomp_hold_feedback_message(bool caught, unsigned expected, int grade, const char *lines[2]);

/* Call at each boot, after the runner's asset area is reset. */
void recomp_hold_feedback_install(void);
/* PC SETTINGS' Hold Feedback row; off by default, and the runner turns it off
   online, where the game's own state must stay the same on both sides. */
void recomp_hold_feedback_set_enabled(bool on);
/* Logged on to DOA ONLINE: no feedback until the session leaves it. */
void recomp_hold_feedback_set_online(bool online);
/* The runner's overlay hook: draws the last outcome for 120 game frames, or
   until Sparring ends. */
void recomp_hold_feedback_overlay(const RecompD3dPresenterTarget *target);
/* The per-frame hold resolver (fighter_hold_reversal_try). */
RecompFunction recomp_hold_feedback_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
