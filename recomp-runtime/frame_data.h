/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FRAME_DATA_H
#define DOA2U_RECOMP_FRAME_DATA_H

#include "runtime.h"
#include "game_hud_text.h"
#include "overlay_hud.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PC Settings' Frame Data row: a panel in Sparring with each side's last move:
   its own startup, active and recovery frames and the frame advantage on hit
   or on guard, measured from the game's motion and hit state, never a table.
   A hit that throws, launches or knocks the defender down, or puts it in a
   critical stun, has no advantage to measure (Free Step Dodge's frame data
   gives KND and CR there), and shows that. */

/* The last move measured for a side. Startup, active and recovery are the
   game's own frames from its per-move record (character data section 0x14).
   For strikes (motion classes 2 and 3), `has_priority` is true and `priority`
   is the byte at +0x1e of the move's section 2 hit record (0..9, lower wins
   simultaneous strike clashes in fighter_strike_priority_compare 0x109830).
   `outcome` is the last contact of that move: a hit, a guard, or a hit that
   knocked the defender down (KNOCKDOWN) or put it in a critical stun
   (CRITICAL), which have no advantage. `advantage` is the defender's
   remaining stun less the attacker's remaining recovery: positive is the
   attacker's. `counter` is how the game scored the hit: NORMAL, CH (counter
   hit) or HCH (high counter hit). The outcome and counter are cleared when
   the side's next attack starts. */
typedef enum RecompFrameDataCounter {
    RECOMP_FRAME_DATA_COUNTER_NORMAL = 0,
    RECOMP_FRAME_DATA_COUNTER_CH = 1,
    RECOMP_FRAME_DATA_COUNTER_HCH = 2,
} RecompFrameDataCounter;

typedef enum RecompFrameDataOutcome {
    RECOMP_FRAME_DATA_NONE = 0,
    RECOMP_FRAME_DATA_HIT = 1,
    RECOMP_FRAME_DATA_GUARD = 2,
    RECOMP_FRAME_DATA_KNOCKDOWN = 3,
    RECOMP_FRAME_DATA_CRITICAL = 4,
} RecompFrameDataOutcome;

typedef struct RecompFrameDataMove {
    bool valid;
    uint16_t move;          /* the game's own move id (0x87ae62) */
    uint16_t startup;
    uint16_t active;
    uint16_t recovery;
    bool has_priority;      /* strikes (class 2 or 3) with a valid section 2 hit record */
    uint8_t priority;       /* section 2 +0x1e (0..9, lower wins simultaneous clashes) */
    RecompFrameDataOutcome outcome;
    int advantage;
    RecompFrameDataCounter counter;
    uint16_t damage;        /* last/base move damage */
    uint16_t damage_pct;    /* damage scaling / revision %; 100 when a move with damage has none read, 0 otherwise */
    uint8_t move_category;  /* 0..5 hiP..lowK, 6 high hold, 7 low hold, 0xff none */
    uint8_t move_kind;      /* RecompOverlayMoveKind */
    uint8_t tracking;       /* RecompOverlayMoveTracking */
} RecompFrameDataMove;

/* One side's panel row: the move's frames (and strike priority when the move
   is a strike), then the one result that applies.
   The outcome label is empty until the move connects. `value` is its number
   (or KND, CR), then " CH" or " HCH" for a counter hit, drawn in `tone`: the
   game's blue for plus, red for minus, the info bar's value colour for zero
   and for a knockdown or critical stun. */
typedef struct RecompFrameDataText {
    char frames[96];        /* "P1  Str 14  Act 2  Rcv 25  Pri 7" (Pri omitted for non-strikes) */
    char outcome[16];       /* "On Hit" or "On Guard"; empty when none */
    char value[12];         /* "+9", "-8", "0", "KND" or "CR", then " CH" or " HCH"; empty when none */
    RecompHudTextTone tone;
} RecompFrameDataText;

/* One frame of the fight state the frame data follows. The runner's hooks
   fill it from guest memory; tests fill it by hand. */
typedef struct RecompFrameDataSample {
    uint16_t move[2];           /* 0x87ae62 + 0x94 side: the move id */
    uint8_t state[2];           /* 0x87ae67 + 0x94 side: the motion class */
    uint8_t new_motion[2];      /* 0x87ae70 + 0x94 side: a new motion started this frame */
    uint8_t hit_overlap[2];     /* 0x87ae72 + 0x94 side: this side's hitbox overlapped the opponent */
    uint8_t actionable[2];      /* 0x87ae7c + 0x94 side: stun ended; fighter can act during the tail */
    uint8_t counter[2];         /* 0xdf3c30 + side: the hit the side took, 1 high counter, 2 or 4 counter */
    uint8_t started[2];         /* fighter_move_start ran for this side since the last hit pass */
    uint8_t started_state[2];   /* motion class set by fighter_move_start (for frame-1 hold/throw catch) */
    uint16_t started_move[2];   /* move id set by fighter_move_start */
    uint16_t started_record[2][3]; /* section 0x14 record for started_move */
    uint16_t record[2][3];      /* section 0x14 per move: startup, active, recovery */
    uint8_t has_priority[2];    /* 1 when priority[side] holds section 2 +0x1e for a strike */
    uint8_t priority[2];        /* strike priority byte (0..9, lower wins simultaneous clashes) */
    uint8_t crouching[2];       /* 0x87ae68 + 0x94 side: 1 while crouching */
    uint8_t airborne[2];        /* 0x87ae6a + 0x94 side: 1 while airborne */
    uint8_t facing_away[2];     /* 0xdf38b0 + side: 1 while back-turned */
    uint16_t move_damage[2];    /* section 2 +0x23: the move's base damage */
    uint16_t hit_damage[2];     /* 0x8a61cc + 0x14 side: last hit's scaled damage (stale between hits) */
    uint16_t hit_pct[2];        /* 0x8a61d0 + 0x14 side: last hit's revision percentage */
    uint16_t combo_damage[2];   /* 0xdf4a04 + 4*(1-side): active combo damage */
    uint16_t crit_damage[2];    /* 0xdf38d8 + 2*(1-side) while critical stun active */
    uint16_t crit_limit[2];     /* 0xdf3c70 + 2*(1-side) while critical stun active */
    uint8_t move_category[2];   /* strikes: section 2 +0x18, 0..5 hiP..lowK; holds: 2/3 mid, 6 high, 7 low; 0xff none */
    uint8_t move_kind[2];       /* RecompOverlayMoveKind */
    uint8_t tracking[2];        /* RecompOverlayMoveTracking */
    uint16_t started_damage[2];
    uint8_t started_category[2];
    uint8_t started_kind[2];
    uint8_t started_tracking[2];
} RecompFrameDataSample;

/* Call at each boot (recomp_combo_hud_install calls this). */
void recomp_frame_data_install(void);
/* PC Settings' Frame Data row: the panel in Sparring and over a Live fight. */
void recomp_frame_data_set_enabled(bool on);
/* Logged on to DOA ONLINE, where Sparring cannot start: the panel shows only
   over a Live fight on rollback (live_session.h). */
void recomp_frame_data_set_online(bool online);
/* The panel's tracking state, which the rollback ring saves and restores with
   the fight so a frame run again counts once (synctest_modules.c). */
size_t recomp_frame_data_state_size(void);
void recomp_frame_data_state_save(void *saved);
void recomp_frame_data_state_restore(const void *saved);
const RecompFrameDataMove *recomp_frame_data_move(unsigned side);
/* One side's panel text, drawn in the game's lettering (game_hud_text.h). */
void recomp_frame_data_text(unsigned side, RecompFrameDataText *text);
/* Updates the host-side view controls (F4 page switch, F5 FIX/RELEASE lock). */
void recomp_frame_data_handle_keys(bool page_down, bool lock_down);
/* Builds the current DOA6-style presenter HUD snapshot (for rendering or tests). */
void recomp_frame_data_snapshot(RecompOverlayFrameData *out);
/* Adds one frame: what the move-start hook and a hit pass, before and after
   the game's own processing, saw. The hit-pass hook calls this. */
void recomp_frame_data_sample(const RecompFrameDataSample *sample);
RecompFunction recomp_frame_data_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
