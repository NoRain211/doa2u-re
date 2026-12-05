/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FRAME_METER_H
#define DOA2U_RECOMP_FRAME_METER_H

#include "game_hud_text.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The frame meter under Sparring's frame data panel: two rows of blocks, one
   per side, a block per frame, coloured by that side's phase on the frame,
   with a one-line summary below. It shows the latest exchange. It starts on
   the first frame either side leaves idle, keeps recording while either side
   is busy and freezes once both have been idle for RECOMP_FRAME_METER_HOLD
   frames, so it can be read. The next frame either side is busy clears it and
   starts a new one. A frame that is not pushed is not recorded. */

typedef enum RecompMeterPhase {
    RECOMP_METER_IDLE = 0,      /* free: may act */
    RECOMP_METER_STARTUP,
    RECOMP_METER_ACTIVE,
    RECOMP_METER_RECOVERY,
    RECOMP_METER_HIT_STUN,
    RECOMP_METER_GUARD_STUN,
    RECOMP_METER_KNOCKDOWN,
    RECOMP_METER_PHASES,
} RecompMeterPhase;

enum {
    RECOMP_FRAME_METER_FRAMES = 80, /* blocks per row; a longer exchange keeps its first 80 frames */
    RECOMP_FRAME_METER_HOLD = 10,   /* both free this many frames: the meter freezes */
};

/* The phase of a tracked move on its frame: frame counts from 1 on the move's
   first frame, startup then active then recovery frames in a row. 0 or a frame
   past the move's end is IDLE. */
RecompMeterPhase recomp_frame_meter_move_phase(unsigned frame, unsigned startup, unsigned active,
    unsigned recovery);

/* Call at each boot, after the runner's asset area is reset: makes the bars'
   sprite. Without it the meter records but draws nothing. */
void recomp_frame_meter_install(void);
/* Forgets the exchange (leaving Sparring, panel off). */
void recomp_frame_meter_reset(void);
/* Adds one frame: each side's phase on it. Once per game frame. */
void recomp_frame_meter_push(RecompMeterPhase p1, RecompMeterPhase p2);

/* The exchange so far. The attacker is the side whose startup came first
   (player 1 on a tie). Startup counts the first move's startup frames; total
   runs from its first startup frame to its first free frame, known once it is
   free (not when it was hit or guarded instead), and covers every move of a
   cancelled string. Advantage is the defender's first frame out of stun less
   the attacker's first free frame, so positive favours the attacker. It is
   known once a new defender stun, begun after the attacker's first startup
   frame and by its free frame, has ended in an idle frame or the defender's
   own move. A whiff, a stun already active at startup, a stun that began
   later, and a cancelled string have none. The summary keeps counting past
   RECOMP_FRAME_METER_FRAMES even though the bars keep their first 80. */
typedef struct RecompFrameMeterSummary {
    bool valid;             /* an attacker started a move in this exchange */
    unsigned attacker;      /* 0 or 1 */
    unsigned startup;
    bool has_total;
    unsigned total;
    bool has_advantage;
    int advantage;
} RecompFrameMeterSummary;
bool recomp_frame_meter_summary(RecompFrameMeterSummary *summary);
/* The summary line, "P1  Startup 4F / Total 13F / Advantage +5F" (0 prints
   as "0F"; parts not yet known are left out), in the game's blue when the exchange favours
   player 1, red for player 2, and the value colour otherwise. False, and
   an empty line, when there is nothing to show. */
bool recomp_frame_meter_text(char *text, size_t size, RecompHudTextTone *tone);

/* Frames recorded, and one side's phase on frame i; for tests. */
unsigned recomp_frame_meter_length(void);
RecompMeterPhase recomp_frame_meter_phase(unsigned side, unsigned frame);
/* True once frozen; for tests. */
bool recomp_frame_meter_frozen(void);

/* Draws the bars and the summary from left, top (640x480 overlay pixels),
   centred in width. Call from a HUD text draw callback. */
void recomp_frame_meter_draw(int left, int top, int width);

#ifdef __cplusplus
}
#endif

#endif
