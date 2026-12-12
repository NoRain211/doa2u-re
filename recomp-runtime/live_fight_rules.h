/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_FIGHT_RULES_H
#define DOA2U_RECOMP_LIVE_FIGHT_RULES_H

/* The decisions of a Live fight's rollback session that read no game state:
   the stop bit both sides share, the rollback player index, when the session
   may predict, which guest RAM its desync check keeps, and what a failed
   session or a departing player does. live_fight.c and netplay_session.cpp
   (RollbackMode::Live) use them; the fight test pins them without the game. */
#include "guest_snapshot.h"
#include "rollback.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A pad button bit no Xbox pad has. A side that asks its lockstep to stop
   rides the request on its next session pad; both sides see it and reset
   their lockstep on that frame. */
enum { RECOMP_LIVE_STOP_BUTTON = 0x8000u };

/* The rollback player index of a fight's two fighters: 0 for the one with the
   lower virtual address, 1 for the other. Both sides must agree, so the
   addresses (network order) are compared as numbers. */
unsigned recomp_live_player_index(uint32_t local_ina, uint32_t opponent_ina);

uint16_t recomp_live_pad_add_stop(uint16_t buttons);
uint16_t recomp_live_pad_mask_stop(uint16_t buttons);
/* True when either side's pad carries the stop request. */
bool recomp_live_pads_carry_stop(uint16_t local, uint16_t remote);

/* Frames the session may run past the other side's pads: lockstep (0) until
   the fight's lockstep batch has started (session frame 10), while the round
   is not live, and while a Live page that writes the profile is open over the
   fight (save_overlay, game_state.h): its save cannot be rewound, so it must
   run on a frame whose pads are confirmed. */
uint32_t recomp_live_window(bool round_live, bool save_overlay, uint32_t frame);

/* The game's own lockstep shape for a delay it asks for in frames
   ((3 * round trip ms + 199) / 100, 0x2946e0): one frame a batch and that many
   batches, unchanged up to 7. Its ring holds 16 batches of 4 frames each, and
   older runners accept 1-4 frames and 2-7 batches, so a longer round trip
   gets more frames per batch instead of more batches. A batch leaves when its
   last frame is read, so its first pad has delay * frames - (frames - 1)
   frames to arrive; this is the fewest frames per batch, then the fewest
   batches, that cover the frames asked for, as far as 4 frames and 7 batches
   go. */
void recomp_live_lockstep_shape(int32_t asked, uint32_t *frames, uint32_t *delay);

/* The ranges of guest RAM a Live fight's desync check ignores: everything
   outside the fight. Fills ignored with at most capacity ranges and returns
   how many, or 0 when they do not fit. */
size_t recomp_live_hash_ignored(RecompRamRange *ignored, size_t capacity);
/* The same ranges the other way round: the sorted spans the check keeps, and
   the sorted spans inside them it still ignores. recomp_snapshots_hash_ranges
   hashes them without the 64 ranges recomp_live_hash_ignored expands to. */
void recomp_live_hash_spans(const RecompRamRange **kept, size_t *kept_count,
    const RecompRamRange **own, size_t *own_count);

/* Why a fight's rollback session ends before its stop frame: a desync, the
   other player's pads going quiet past the grace, a rewind that could not be
   loaded, the other runner quitting or timing out, the other runner's own
   session failing on its desync or rewind, or a profile write that landed on
   a frame the other player's pads proved wrong. */
typedef enum RecompLiveEnd {
    RECOMP_LIVE_END_DESYNC,
    RECOMP_LIVE_END_TIMEOUT,
    RECOMP_LIVE_END_REWIND,
    RECOMP_LIVE_END_PEER_LEFT,
    RECOMP_LIVE_END_PEER_ENDED,
    /* Non-leaving session end (both players stay connected, like DESYNC/REWIND). */
    RECOMP_LIVE_END_SAVE,
} RecompLiveEnd;

/* The stop id a non-Live session reports for an end. */
const char *recomp_live_end_stop_id(RecompLiveEnd end);
/* The stop id of a failed session's goodbye reason byte (1 + its end), or
   "reason unknown" for 0 (an older runner) or a byte out of range. */
const char *recomp_live_end_reason_id(uint8_t reason);

/* True when an end loses the other player, so the game's own session must
   end too. After a desync or a failed rewind, on either side, both players
   stay connected and both games' lockstep carries the match on; one game
   ending its session alone would leave the other's lockstep waiting. */
bool recomp_live_end_leaves(RecompLiveEnd end);

/* What an end does, supplied by netplay_session.cpp: tell the other player
   over the session's route, stop this runner as every other session does, or
   hand the fight back to the game's own Live code. */
typedef struct RecompLiveEndOps {
    void *context;
    /* Leaves when recomp_live_end_leaves(end), so both sides end the game's session alike. */
    void (*tell_opponent)(void *context, RecompLiveEnd end);
    void (*stop_runner)(void *context, const char *stop_id);
    void (*hand_back)(void *context, const char *stop_id);
} RecompLiveEndOps;

/* Ends a fight's rollback session where it failed or the other player left
   (docs/xbox-live.md). A Live fight tells the other player unless the end came from
   them, and hands the fight back to the game's own Live code and lockstep;
   every other session calls stop_runner, unchanged. True when the fight went
   back to the game, so the caller must return at once. */
bool recomp_live_end_session(bool live, RecompLiveEnd end, const RecompLiveEndOps *ops);

#ifdef __cplusplus
}
#endif

#endif
