/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_data.h"
#include "frame_meter.h"
#include "live_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sparring's and Live rollback's frame data, read from the game's own state:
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
     playing in class 7 or 9;
   - counter level (0xdf3c30 + side): set by fighter_hit_reaction_select
     (0x112be0) when it picks the reaction: 0 none, 1 high counter, 2 counter,
     3 a hit on a stunned fighter, 4 a hit from behind. The game's popups name
     1 HI COUNTER BLOW and 2 and 4 COUNTER BLOW (0xb5c90).
   Both attacker recovery (class -> 0 in fighter_states_update, seen on the
   next hit pass) and defender stun end (actionable -> 1 in task 9, seen on the
   next hit pass) mark the exact frame_clock on which fighter_states_update
   first lets that fighter act, so advantage = defender_free - attacker_free
   with no offset. Nothing here writes guest memory. */
enum {
    BATTLE_MODE = 0x0087cfa0u,
    PAUSE_MENU_OPEN = 0x0087ae02u, /* g_pause_menu_open */

    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_PAIRED = 0x0087ae66u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_NEW_MOTION = 0x0087ae70u,
    FRAME_HIT_OVERLAP = 0x0087ae72u,
    FRAME_ACTIONABLE = 0x0087ae7cu,
    FRAME_COUNTER = 0x00df3c30u,
    FRAME_FIGHTER_STRIDE = 0x94u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_BANK_LIMIT = 4u,         /* g_character_data_sections holds 4 character slots */
    FRAME_SECTIONS = 0x008a3cf8u,
    FRAME_MOTION_SECTION = 0u,     /* 8 bytes per move id: hit slot byte at +4 */
    FRAME_HIT_SECTION = 2u,        /* 0x24 bytes per hit slot: strike priority byte at +0x1e */
    FRAME_HIT_STRIDE = 0x24u,
    FRAME_HIT_PRIORITY = 0x1eu,
    FRAME_NO_HIT_SLOT = 0xffu,
    FRAME_MOVE_SECTION = 0x14u,    /* 12 bytes per move id: startup, active, recovery, ... */
    FRAME_MOVE_LIMIT = 0x400u,     /* bounds section 0x14 reads, matching hold_feedback.c */
    FRAME_PLAIN_HIT_LIMIT = 0xeeu, /* class 9 < 0xee: plain hit stun (0x114460); >= 0xee: launch/KND */
    FRAME_WATCH_LIMIT = 240u,
    GAME_MODE_STATE = 0x008a56d0u,    /* 5 while inside a match (game_mode_match_update) */
    BATTLE_STATE = 0x00878394u,       /* 2 during active fighting (battle_sim_task) */
    TASKS_SUSPENDED = 0x008783c9u,    /* non-zero while paused / frozen */
    SPARRING_MENU_OPEN = 0x00eb8672u, /* non-zero while Sparring's own settings menu is open */
    FRAME_MOVE_START = 0x0010cce0u,
    FRAME_HIT_PASS = 0x00107170u,
    FRAME_FIGHT_RESET = 0x001112e0u,

    /* Panel placement in the 640x480 layer: centred just under Sparring's info
       bar (which ends near y 71), clear of the hold-feedback band (344-380)
       and the game's input display along the bottom. A Live fight has no info
       bar or input display, so there the panel goes under the hold-feedback band. */
    FRAME_DATA_TOP = 80,
    FRAME_DATA_TOP_LIVE = 392,
    FRAME_DATA_GAP = 12,
};

/* A little under the info bar's 0.9, so the panel reads as secondary to it. */
static const float FRAME_DATA_SCALE = 0.75f;

extern void sub_0010CCE0(void);
extern void sub_00107170(void);
extern void sub_001112E0(void);

typedef struct FrameTracker {
    bool tracking;
    bool has_priority;
    uint8_t state;
    uint8_t priority;
    uint16_t move, frames, startup, active, recovery;
    uint32_t seq;
} FrameTracker;

typedef struct FrameWatch {
    bool active, attacker_done, defender_done;
    uint8_t attacker, defender, kind; /* 1 hit (class 9 < 0xee), 2 guard (class 7) */
    RecompFrameDataCounter counter;
    uint16_t move, defender_move;
    uint32_t seq, frame0, attacker_free, defender_free;
} FrameWatch;

static bool frame_data_on, frame_data_online;
static bool frame_live; /* the last hit pass or present ran in a Live rollback fight */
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

/* The hooks and the sample do nothing unless the panel is on, and logged on to
   DOA ONLINE only in a Live fight on rollback: they read guest memory every
   frame. A fight the game keeps on its own lockstep shows nothing. */
static bool frame_active(void) { return frame_data_on && (!frame_data_online || recomp_live_rollback_active()); }
static void frame_data_sync(void);
static void frame_data_reset(void);
static void frame_clear_started(void);

static void frame_follow_live(void)
{
    const bool live = frame_data_online && recomp_live_rollback_active();
    if (live != frame_live) frame_data_reset();
    frame_live = live;
}

static bool frame_sparring_mode(void)
{
    const uint8_t mode = *recomp_memory(BATTLE_MODE, 1u);
    return mode == 9u || mode == 10u;
}

static bool frame_in_tracked_match(void)
{
    return (frame_data_online ? recomp_live_rollback_active() : frame_sparring_mode()) &&
        *recomp_memory(GAME_MODE_STATE, 1u) == 5u;
}

static bool frame_in_tracked_fight(void)
{
    return frame_in_tracked_match() &&
        *recomp_memory(BATTLE_STATE, 1u) == 2u &&
        *recomp_memory(TASKS_SUSPENDED, 1u) == 0u;
}

static bool frame_panel_visible(void)
{
    return frame_active() && frame_in_tracked_fight() &&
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

/* Strike priority byte read by fighter_strike_priority_compare (0x109830):
   section 0 (+4 + move * 8, partner's bank when paired) holds the hit slot,
   which indexes side's own section 2 (+0x1e + slot * 0x24). Values are 0..9
   with lower winning simultaneous strike clashes. Only strikes (classes 2 and
   3) index section 2. */
static bool frame_priority(unsigned side, uint16_t move, uint8_t *out)
{
    *out = 0u;
    if (move == 0u || move >= FRAME_MOVE_LIMIT) return false;
    const unsigned data_side = *recomp_memory(FRAME_PAIRED + FRAME_FIGHTER_STRIDE * side, 1u) == 1u ? side ^ 1u : side;
    const uint32_t bank0 = *recomp_memory(FRAME_BANK + FRAME_FIGHTER_STRIDE * data_side, 1u);
    const uint32_t bank2 = *recomp_memory(FRAME_BANK + FRAME_FIGHTER_STRIDE * side, 1u);
    if (bank0 >= FRAME_BANK_LIMIT || bank2 >= FRAME_BANK_LIMIT) return false;
    const uint32_t section0 = *recomp_memory_u32(FRAME_SECTIONS + (bank0 * 0x21u + FRAME_MOTION_SECTION) * 4u);
    const uint32_t section2 = *recomp_memory_u32(FRAME_SECTIONS + (bank2 * 0x21u + FRAME_HIT_SECTION) * 4u);
    if (section0 == 0u || section2 == 0u) return false;
    const uint64_t slot_addr = (uint64_t)section0 + 4u + (uint64_t)move * 8u;
    if (!frame_in_ram(slot_addr, 1u)) return false;
    const uint8_t slot = *recomp_memory((uint32_t)slot_addr, 1u);
    if (slot == FRAME_NO_HIT_SLOT) return false;
    const uint64_t prio_addr = (uint64_t)section2 + (uint64_t)slot * FRAME_HIT_STRIDE + FRAME_HIT_PRIORITY;
    if (!frame_in_ram(prio_addr, 1u)) return false;
    *out = *recomp_memory((uint32_t)prio_addr, 1u);
    return true;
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
static bool frame_strike(unsigned state) { return state == 2u || state == 3u; }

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
    move->has_priority = track->has_priority;
    move->priority = track->priority;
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

static RecompFrameDataCounter frame_counter_tag(uint8_t level)
{
    return level == 1u ? RECOMP_FRAME_DATA_COUNTER_HCH
        : level == 2u || level == 4u ? RECOMP_FRAME_DATA_COUNTER_CH
        : RECOMP_FRAME_DATA_COUNTER_NORMAL;
}

static void frame_set_result(unsigned attacker, uint16_t move_id, uint32_t seq, int outcome, RecompFrameDataCounter counter,
    const char *what)
{
    RecompFrameDataMove *move = &frame_move[attacker];
    if (move->valid && frame_move_seq[attacker] == seq && move->move == move_id) {
        move->outcome = outcome;
        move->advantage = 0;
        move->counter = counter;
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
    track->has_priority = sample->has_priority[side] != 0u;
    track->priority = track->has_priority ? sample->priority[side] : 0u;
    track->seq = frame_next_seq;
    /* The last move's result is shown until the next move starts; this move
       has none until it connects. */
    frame_move[side].outcome = RECOMP_FRAME_DATA_NONE;
    frame_move[side].advantage = 0;
    frame_move[side].counter = RECOMP_FRAME_DATA_COUNTER_NORMAL;
    frame_publish(side);
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: START s=%u move=%03x cls=%u c=%u record=%u/%u/%u pri=%d\n",
            side, track->move, track->state, frame_clock, track->startup, track->active, track->recovery,
            track->has_priority ? (int)track->priority : -1);
}

/* Classify a contact resolved on this frame by fighter_interaction_resolve:
   class 7 is guard stun, class 8 is critical stun (both holdable < 0xee and
   unholdable >= 0xee; 0xdf38c0 lags clearing until fighter_states_update and
   is not read here), class 9 with move < 0xee is normal hit stun, and class 9
   >= 0xee or 10/11/12/15 is a knockdown/launch/throw/hold. */
static void frame_contact(unsigned attacker, unsigned defender, const FrameTracker *track, bool ended_free,
    const RecompFrameDataSample *sample)
{
    FrameWatch *watch = &frame_watch[attacker];
    const unsigned state = sample->state[defender];
    const uint16_t def_move = sample->move[defender];
    const RecompFrameDataCounter counter = frame_counter_tag(sample->counter[defender]);

    if (state == 8u) {
        watch->active = false;
        frame_set_result(attacker, track->move, track->seq, RECOMP_FRAME_DATA_CRITICAL, counter, "critical stun");
        return;
    }
    if (frame_knockdown_reaction(state, def_move)) {
        watch->active = false;
        frame_set_result(attacker, track->move, track->seq, RECOMP_FRAME_DATA_KNOCKDOWN, counter,
            "knocked down or launched");
        return;
    }
    uint8_t kind = 0u;
    if (state == 7u) kind = 2u;
    else if (frame_plain_hit(state, def_move)) kind = 1u;
    else return;

    watch->active = true;
    watch->attacker_done = ended_free;
    watch->defender_done = false;
    watch->attacker = (uint8_t)attacker;
    watch->defender = (uint8_t)defender;
    watch->kind = kind;
    watch->counter = kind == 1u ? counter : RECOMP_FRAME_DATA_COUNTER_NORMAL;
    watch->move = track->move;
    watch->defender_move = def_move;
    watch->seq = track->seq;
    watch->frame0 = frame_clock;
    watch->attacker_free = ended_free ? frame_clock : 0u;
    watch->defender_free = 0u;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u %s with move %03x at frame %u (def move=%03x cls=%u counter=%u)\n",
            attacker, kind == 1u ? "hits" : "is guarded by", track->move, frame_clock, def_move, state,
            sample->counter[defender]);
}

static void frame_watch_finish(FrameWatch *watch)
{
    const int advantage = (int)(watch->defender_free - watch->attacker_free);
    RecompFrameDataMove *move = &frame_move[watch->attacker];
    if (move->valid && frame_move_seq[watch->attacker] == watch->seq && move->move == watch->move) {
        move->outcome = watch->kind == 1u ? RECOMP_FRAME_DATA_HIT : RECOMP_FRAME_DATA_GUARD;
        move->advantage = advantage;
        move->counter = watch->counter;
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
                RECOMP_FRAME_DATA_KNOCKDOWN, watch->counter, "hit stun ended in a knockdown");
            watch->active = false;
            return;
        } else if (watch->kind == 1u && defender_state == 8u) {
            frame_set_result(watch->attacker, watch->move, watch->seq,
                RECOMP_FRAME_DATA_CRITICAL, watch->counter, "hit stun became critical stun");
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

/* A side's phase for the frame meter: a stun first (with 0x87ae7c ending
   guard and plain hit stun so visual recovery tails count as idle, matching
   the panel's advantage), then its tracked move's frame, then an attack class
   (recovering) or free. Any other class is not a fight state: idle. */
static RecompMeterPhase frame_meter_phase(unsigned side, const RecompFrameDataSample *sample)
{
    const unsigned state = sample->state[side];
    const uint16_t move = sample->move[side];
    const bool stun_ended = sample->new_motion[side] == 0u && sample->actionable[side] != 0u;
    if (state == 7u) return stun_ended ? RECOMP_METER_IDLE : RECOMP_METER_GUARD_STUN;
    if (state == 8u) return RECOMP_METER_HIT_STUN;
    if (frame_plain_hit(state, move)) return stun_ended ? RECOMP_METER_IDLE : RECOMP_METER_HIT_STUN;
    if (frame_knockdown_reaction(state, move)) return RECOMP_METER_KNOCKDOWN;
    const FrameTracker *track = &frame_track[side];
    if (track->tracking) {
        const RecompMeterPhase phase =
            recomp_frame_meter_move_phase(track->frames, track->startup, track->active, track->recovery);
        /* A move held past its record is still recovering. */
        return phase == RECOMP_METER_IDLE ? RECOMP_METER_RECOVERY : phase;
    }
    return frame_attacking(state) ? RECOMP_METER_RECOVERY : RECOMP_METER_IDLE;
}

void recomp_frame_data_sample(const RecompFrameDataSample *sample)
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
            fprintf(stderr, "recomp frame data: c=%u s=%u started=%u move=%03x cls=%u->%u new=%u ovl=%u act=%u ctr=%u rec=%u/%u/%u\n",
                frame_clock, side, sample->started[side], sample->move[side], frame_trace_state[side], sample->state[side],
                sample->new_motion[side], sample->hit_overlap[side], sample->actionable[side], sample->counter[side],
                sample->record[side][0], sample->record[side][1], sample->record[side][2]);
        frame_trace_state[side] = sample->state[side];
    }

    const FrameTracker before[2] = {frame_track[0], frame_track[1]};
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

    /* Resolve contacts started this frame by fighter_interaction_resolve. */
    for (unsigned defender = 0u; defender < 2u; ++defender) {
        const unsigned attacker = 1u - defender;
        if (sample->new_motion[defender] == 0u || !frame_reaction(sample->state[defender])) continue;
        /* A throw attempt (16) or hold attempt (5) that connected switches the
           attacker directly into class 4/6 and the defender into class 10/11.
           A 0-frame hold can catch before the first hit pass sees class 5, so
           check both before[] and the attempt recorded at fighter_move_start. */
        const bool prev_throw = before[attacker].tracking && before[attacker].state == 16u;
        const bool start_throw = sample->started[attacker] != 0u && sample->started_state[attacker] == 16u;
        const bool throw_catch = (prev_throw || start_throw) &&
            sample->state[attacker] == 4u && sample->state[defender] == 10u;
        const bool prev_hold = before[attacker].tracking && before[attacker].state == 5u;
        const bool start_hold = sample->started[attacker] != 0u && sample->started_state[attacker] == 5u;
        const bool hold_catch = (prev_hold || start_hold) &&
            sample->state[attacker] == 6u && sample->state[defender] == 11u;
        if (throw_catch || hold_catch) {
            if (frame_watch[attacker].active)
                frame_watch_drop(&frame_watch[attacker], throw_catch ? "throw connected" : "hold connected");
            uint16_t catch_move = before[attacker].move;
            uint32_t catch_seq = before[attacker].seq;
            if ((throw_catch && start_throw) || (hold_catch && start_hold)) {
                if (++frame_next_seq == 0u) frame_next_seq = 1u;
                RecompFrameDataMove *move = &frame_move[attacker];
                const uint16_t *rec = sample->started_record[attacker];
                move->valid = rec[0] != 0u || rec[1] != 0u || rec[2] != 0u;
                move->move = sample->started_move[attacker];
                move->startup = rec[0];
                move->active = rec[1];
                move->recovery = rec[2];
                move->has_priority = false;
                move->priority = 0u;
                move->outcome = RECOMP_FRAME_DATA_NONE;
                move->advantage = 0;
                move->counter = RECOMP_FRAME_DATA_COUNTER_NORMAL;
                frame_move_seq[attacker] = frame_next_seq;
                catch_move = move->move;
                catch_seq = frame_next_seq;
            }
            frame_set_result(attacker, catch_move, catch_seq, RECOMP_FRAME_DATA_KNOCKDOWN,
                frame_counter_tag(sample->counter[defender]), throw_catch ? "throw connected" : "hold connected");
            continue;
        }
        const FrameTracker *now = &frame_track[attacker];
        const FrameTracker *prev = &before[attacker];
        if (sample->hit_overlap[attacker] != 0u) {
            const FrameTracker *source = NULL;
            bool ended_free = false;
            if (now->tracking) {
                source = now;
            } else if (prev->tracking && frame_free(sample->state[attacker])) {
                source = prev;
                ended_free = true;
            }
            if (source != NULL) {
                frame_contact(attacker, defender, source, ended_free, sample);
                continue;
            }
        }
        if (frame_watch[attacker].active && !frame_watch[attacker].defender_done) {
            /* A new reaction on the defender outside the tracked move (e.g. a
               wall splat or stage hazard) ends any in-progress advantage watch. */
            if (frame_watch[attacker].kind == 1u &&
                frame_knockdown_reaction(sample->state[defender], sample->move[defender])) {
                frame_set_result(attacker, frame_watch[attacker].move, frame_watch[attacker].seq,
                    RECOMP_FRAME_DATA_KNOCKDOWN, frame_watch[attacker].counter, "hit stun ended in a knockdown");
                frame_watch[attacker].active = false;
            } else {
                frame_watch_drop(&frame_watch[attacker], "contact outside a tracked move");
            }
        }
    }

    for (unsigned side = 0u; side < 2u; ++side)
        frame_watch_tick(&frame_watch[side], sample);

    /* The frame meter is offline-only: its state is not in the rollback ring,
       so a Live rollback replay must never push duplicate frames to it.
       Outside Sparring and Training, where it is not drawn, it resets so it
       never shows a stale exchange. */
    if (!frame_data_online) {
        if (frame_sparring_mode())
            recomp_frame_meter_push(frame_meter_phase(0u, sample), frame_meter_phase(1u, sample));
        else
            recomp_frame_meter_reset();
    }
}

/* The hooks: a move start sets its side's bit for the next hit pass; a hit
   pass reads the guest state in Sparring/Training or Live rollback after
   fighter_interaction_resolve; battle_fight_state_reset clears tracked state
   on fight start and Sparring reset. Outside active tracked fights, each is
   only the game's own function. */
static void frame_clear_started(void)
{
    frame_started = 0u;
    memset(frame_started_state, 0, sizeof frame_started_state);
    memset(frame_started_move, 0, sizeof frame_started_move);
    memset(frame_started_record, 0, sizeof frame_started_record);
}

static void frame_move_start(void)
{
    if (!frame_active() || !frame_in_tracked_fight()) {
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
    frame_follow_live();
    if (!frame_active()) {
        frame_clear_started();
        sub_00107170();
        return;
    }
    if (!frame_in_tracked_fight()) {
        frame_clear_started();
        if (!frame_in_tracked_match()) frame_data_reset();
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
        if (frame_attacking(sample.state[side])) {
            frame_record(side, sample.move[side], sample.record[side]);
            if (frame_strike(sample.state[side]) &&
                frame_priority(side, sample.move[side], &sample.priority[side]))
                sample.has_priority[side] = 1u;
        }
    }
    /* The hit pass may start a move; that bit belongs to the next sample. */
    frame_clear_started();
    sub_00107170();
    for (unsigned side = 0u; side < 2u; ++side)
        sample.counter[side] = *recomp_memory(FRAME_COUNTER + side, 1u);
    recomp_frame_data_sample(&sample);
}

static void frame_fight_reset(void)
{
    sub_001112E0();
    if (frame_active()) frame_data_reset();
}

const RecompFrameDataMove *recomp_frame_data_move(unsigned side)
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
    recomp_frame_meter_reset();
}

typedef struct FrameDataState {
    FrameTracker track[2];
    RecompFrameDataMove move[2];
    uint32_t move_seq[2];
    uint32_t next_seq;
    FrameWatch watch[2];
    uint32_t clock;
    uint16_t last_move[2];
    uint8_t started;
    uint8_t started_state[2];
    uint16_t started_move[2];
    uint16_t started_record[2][3];
    bool live;
} FrameDataState;

size_t recomp_frame_data_state_size(void) { return sizeof(FrameDataState); }

void recomp_frame_data_state_save(void *saved)
{
    FrameDataState *state = saved;
    memset(state, 0, sizeof *state);
    memcpy(state->track, frame_track, sizeof frame_track);
    memcpy(state->move, frame_move, sizeof frame_move);
    memcpy(state->move_seq, frame_move_seq, sizeof frame_move_seq);
    state->next_seq = frame_next_seq;
    memcpy(state->watch, frame_watch, sizeof frame_watch);
    state->clock = frame_clock;
    memcpy(state->last_move, frame_last_move, sizeof frame_last_move);
    state->started = frame_started;
    memcpy(state->started_state, frame_started_state, sizeof frame_started_state);
    memcpy(state->started_move, frame_started_move, sizeof frame_started_move);
    memcpy(state->started_record, frame_started_record, sizeof frame_started_record);
    state->live = frame_live;
}

void recomp_frame_data_state_restore(const void *saved)
{
    const FrameDataState *state = saved;
    memcpy(frame_track, state->track, sizeof frame_track);
    memcpy(frame_move, state->move, sizeof frame_move);
    memcpy(frame_move_seq, state->move_seq, sizeof frame_move_seq);
    frame_next_seq = state->next_seq;
    memcpy(frame_watch, state->watch, sizeof frame_watch);
    frame_clock = state->clock;
    memcpy(frame_last_move, state->last_move, sizeof frame_last_move);
    frame_started = state->started;
    memcpy(frame_started_state, state->started_state, sizeof frame_started_state);
    memcpy(frame_started_move, state->started_move, sizeof frame_started_move);
    memcpy(frame_started_record, state->started_record, sizeof frame_started_record);
    frame_live = state->live;
}

void recomp_frame_data_set_enabled(bool on)
{
    if (!on) frame_data_reset();
    frame_data_on = on;
    frame_data_sync();
}

void recomp_frame_data_set_online(bool online)
{
    /* The clock stops online outside rollback, so nothing tracked before the switch is good after it. */
    if (online != frame_data_online) frame_data_reset();
    frame_data_online = online;
    frame_data_sync();
}

void recomp_frame_data_text(unsigned side, RecompFrameDataText *text)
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
    if (move->has_priority)
        snprintf(text->frames, sizeof text->frames, "P%u  Str %u  Act %u  Rcv %u  Pri %u",
            side + 1u, move->startup, move->active, move->recovery, move->priority);
    else
        snprintf(text->frames, sizeof text->frames, "P%u  Str %u  Act %u  Rcv %u",
            side + 1u, move->startup, move->active, move->recovery);
    if (move->outcome == RECOMP_FRAME_DATA_NONE) return;
    const char *tag = move->counter == RECOMP_FRAME_DATA_COUNTER_HCH ? " HCH"
        : move->counter == RECOMP_FRAME_DATA_COUNTER_CH ? " CH" : "";
    if (move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN || move->outcome == RECOMP_FRAME_DATA_CRITICAL) {
        snprintf(text->value, sizeof text->value, "%s%s",
            move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN ? "KND" : "CR", tag);
        snprintf(text->outcome, sizeof text->outcome, "On Hit");
        return;
    }
    if (move->advantage > 0) snprintf(text->value, sizeof text->value, "+%d%s", move->advantage, tag);
    else snprintf(text->value, sizeof text->value, "%d%s", move->advantage, tag);
    snprintf(text->outcome, sizeof text->outcome, "%s", move->outcome == RECOMP_FRAME_DATA_HIT ? "On Hit" : "On Guard");
    text->tone = move->advantage > 0 ? RECOMP_HUD_TEXT_POSITIVE
        : move->advantage < 0 ? RECOMP_HUD_TEXT_NEGATIVE : RECOMP_HUD_TEXT_VALUE;
}

/* The panel is lettered in the game's own text, as Sparring's info bar is.
   Each side is one row: its frames, then its result starting in a column a
   fixed distance along, so the result does not move as it comes and goes. */
static void frame_data_draw(void)
{
    frame_follow_live();
    if (!frame_active()) return;
    if (!frame_in_tracked_match()) {
        frame_data_reset();
        return;
    }
    if (!frame_panel_visible()) return;
    if (!frame_move[0].valid && !frame_move[1].valid) return;

    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    style.scale = FRAME_DATA_SCALE;
    const int line = recomp_hud_text_height(style.scale);
    if (line < 0) return; /* the font is not loaded yet */
    /* Cache the fixed column reference widths for the active font metrics. */
    if (!frame_draw_metrics.valid || frame_draw_metrics.line != line || frame_draw_metrics.scale != style.scale) {
        const int ref_frames = recomp_hud_text_width("P1  Str 99  Act 9  Rcv 99  Pri 9", RECOMP_HUD_TEXT_LABEL, &style);
        const int ref_outcome = recomp_hud_text_width("On Hit -99 HCH", RECOMP_HUD_TEXT_LABEL, &style);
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
        recomp_frame_data_text(side, &text[side]);
        const int w = recomp_hud_text_width(text[side].frames, RECOMP_HUD_TEXT_LABEL, &style);
        if (w < 0) return;
        if (w > frames_w) frames_w = w;
    }

    int left = (640 - (frames_w + FRAME_DATA_GAP + outcome_w)) / 2;
    if (left < 0) left = 0;
    for (unsigned side = 0u; side < 2u; ++side) {
        const int y = (frame_data_online ? FRAME_DATA_TOP_LIVE : FRAME_DATA_TOP) + (line + 2) * (int)side;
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
    /* The meter's bars and summary go under the two rows, offline only. */
    if (!frame_data_online)
        recomp_frame_meter_draw(0, FRAME_DATA_TOP + 2 * (line + 2) + 4, 640);
}

/* The panel's text callback stays registered whenever the panel is on so Live
   rollback transitions are observed at present; an off panel leaves the flush
   alone. */
static void frame_data_sync(void)
{
    if (frame_data_on) recomp_hud_text_add_draw(frame_data_draw);
    else recomp_hud_text_remove_draw(frame_data_draw);
}

void recomp_frame_data_install(void)
{
    frame_next_seq = 0u;
    frame_data_reset();
    frame_live = false;
    memset(&frame_draw_metrics, 0, sizeof frame_draw_metrics);
    const char *trace = getenv("RECOMP_FRAME_DATA_TRACE");
    frame_trace = trace != NULL ? atoi(trace) : 0;
    frame_data_sync();
}

RecompFunction recomp_frame_data_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case FRAME_MOVE_START: return frame_move_start;
    case FRAME_HIT_PASS: return frame_hit_pass;
    case FRAME_FIGHT_RESET: return frame_fight_reset;
    default: return NULL;
    }
}
