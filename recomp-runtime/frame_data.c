/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_data.h"
#include "live_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sparring's frame data, read from the game's own state:
   - the move id, 0x87ae62 + 0x94 side (u16), set by fighter_move_start
     (0x10cce0, cdecl (move, side, x): the side is the word at esp+8);
   - the move's own frame record: character data section 0x14, 12 bytes per
     move id, whose first three words are the startup, active and recovery
     frames (FUN_001098c0 loads them into 0x87d490..);
   - the motion class, 0x87ae67 + 0x94 side (fighter_states_update, 0x115eb0,
     runs a state per class: 0 idle, 1-2 walk and run, 3/4 the attacks seen
     here, 8-13 hit reactions and knockdowns, 0x10 a menu motion);
   - the damage counter, 0x87ae56 + 0x94 side, which rises on a contact (a
     hit or a guard) and marks the frame the hitbox met the other fighter.
   fighter_hit_frame_process (0x107170, cdecl, no arguments read here) runs once per frame: its three call
   sites are three modes of the one battle task loop, which yields once per
   pass, and the stage hazards it also handles are inside that pass. Only a
   synctest or rollback replay runs frames twice, and frame data is off there.
   battle_frame_update runs fighter_hit_frame_process before
   fighter_states_update, so a hitbox or class change made during a frame's
   state update is first seen by the next frame's hit pass: the state-change
   frame is the sample before it. Nothing here writes guest memory. */
enum {
    BATTLE_MODE = 0x0087cfa0u,
    FIGHTER_DAMAGE = 0x0087ae56u,  /* + 0x94 d: side d's pending/hit damage (16-bit) */
    SIDE_STRIDE = 0x94u,
    CRITICAL = 0x00df38c0u,

    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_CONNECTED = 0x0087ae86u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_SECTIONS = 0x008a3cf8u,
    FRAME_MOVE_SECTION = 0x14u,    /* 12 bytes per move id: startup, active, recovery, ... */
    FRAME_WATCH_LIMIT = 240u,
    FRAME_MOVE_START = 0x0010cce0u,
    FRAME_HIT_PASS = 0x00107170u,

    /* Panel placement in the 640x480 layer: centred just under Sparring's info
       bar (which ends near y 71), clear of the hold-feedback band (344-380)
       and the game's input display along the bottom. A Live fight has no info
       bar or input display, so there the panel goes under the hold-feedback band. */
    FRAME_DATA_TOP = 80,
    FRAME_DATA_TOP_LIVE = 392,
    FRAME_DATA_GAP = 14,
};

extern void sub_0010CCE0(void);
extern void sub_00107170(void);

typedef struct FrameTracker {
    bool tracking;
    uint16_t move, frames, startup, active, recovery;
} FrameTracker;

typedef struct FrameWatch {
    bool active, entered;
    uint8_t attacker, defender, kind; /* 0 until the next frame says hit (1) or guard (2) */
    uint16_t move, defender_move;     /* defender_move: its reaction's move id, set when classified */
    uint32_t frame0, attacker_free, defender_free;
} FrameWatch;

static bool frame_data_on, frame_data_online;
static bool frame_live; /* the last hit pass ran in a Live rollback fight */
static FrameTracker frame_track[2];
static RecompFrameDataMove frame_move[2];
static FrameWatch frame_watch;
static uint32_t frame_clock;
static uint16_t frame_damage[2], frame_last_move[2];
static bool frame_damage_known;
static uint8_t frame_started;
static int frame_trace; /* RECOMP_FRAME_DATA_TRACE, read at install: 1 events, 2 every sample too */
static uint8_t frame_trace_state[2];

static float frame_width_cache_scale = -1.0f;
static int frame_width_cache_min = -1;
static int frame_width_cache_outcome = -1;
static int frame_width_cache_space = -1;

/* The hooks and the sample do nothing unless the panel is on, and logged on to
   DOA ONLINE only in a Live fight on rollback: they read guest memory every
   frame. A fight the game keeps on its own lockstep shows nothing. */
static bool frame_active(void) { return frame_data_on && (!frame_data_online || recomp_live_rollback_active()); }
static void frame_data_sync(void);
static void frame_data_reset(void);

static void frame_follow_live(void)
{
    const bool live = frame_data_online && recomp_live_rollback_active();
    if (live != frame_live) frame_data_reset();
    frame_live = live;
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
   12-byte record per move id (FUN_001098c0 loads record +0, +2 and +4 into
   0x87d490, 0x87d568 and 0x87ae04). The first three words are the move's
   startup, active and recovery frames. The table is a guest pointer and the
   move id any 16-bit value, so a record outside guest RAM reads as none. */
static void frame_record(unsigned side, uint16_t move, uint16_t out[3])
{
    out[0] = out[1] = out[2] = 0u;
    const uint32_t bank = *recomp_memory(FRAME_BANK + SIDE_STRIDE * side, 1u);
    const uint32_t table = *recomp_memory_u32(FRAME_SECTIONS + (bank * 0x21u + FRAME_MOVE_SECTION) * 4u);
    if (table == 0u || move == 0u) return;
    const uint64_t record = (uint64_t)table + (uint64_t)move * 12u;
    if (!frame_in_ram(record, 6u)) return;
    for (unsigned i = 0u; i < 3u; ++i) out[i] = *recomp_memory_u16((uint32_t)record + 2u * i);
}

/* The game's motion classes, read off live fights (fighter_states_update,
   0x115eb0, runs a state per class): 0 idle, 1-2 walk and run, 3 and 4 the
   attacks measured here, 8-13 hit reactions and knockdowns (9 a guard), 0x10
   a menu motion. A move is tracked from its start while its class is an
   attack. */
static bool frame_attacking(unsigned state) { return state >= 3u && state <= 7u; }
static bool frame_free(unsigned state) { return state <= 2u; }
static bool frame_stunned(unsigned state) { return state >= 8u && state <= 13u; }
/* A plain reaction is one move held in one class from the contact to its end:
   class 8, 10 or 11 for a hit, 9 for a guard. A chain of reactions (a guard
   break, a knockdown and its get-up) changes the move id and passes through
   12 and 13, and is not a frame advantage. */
static bool frame_hit_stun(unsigned state) { return state == 8u || state == 10u || state == 11u; }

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
}

/* A measurement that no longer means what it was started for is dropped, not
   finished: the panel keeps the move's frames and shows no result. */
static void frame_watch_drop(const char *why)
{
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x dropped at frame %u: %s\n",
            frame_watch.attacker, frame_watch.move, frame_clock, why);
    frame_watch.active = false;
}

/* `state` is the side's class in the sample that ended the move. */
static void frame_finish(unsigned side, unsigned state)
{
    FrameTracker *track = &frame_track[side];
    if (!track->tracking) return;
    frame_publish(side);
    track->tracking = false;
    if (frame_watch.active && frame_watch.attacker == side && frame_watch.move == track->move &&
        frame_watch.attacker_free == 0u) {
        /* The move ended during the previous frame's state update; if this
           sample is its idle, it is the first frame after it, which is the
           attacker's first free frame. A move that ended in a hit reaction
           (a trade) has none. */
        if (frame_free(state)) frame_watch.attacker_free = frame_clock;
        else if (frame_stunned(state)) frame_watch_drop("attacker was struck out of the move");
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: END s=%u move=%03x c=%u frames=%u record=%u/%u/%u\n", side,
            track->move, frame_clock, track->frames, track->startup, track->active, track->recovery);
}

static void frame_begin(unsigned side, const RecompFrameDataSample *sample)
{
    FrameTracker *track = &frame_track[side];
    /* A string or a cancel: the earlier move never had a free frame to measure from. */
    if (frame_watch.active && frame_watch.attacker == side && frame_watch.attacker_free == 0u)
        frame_watch_drop("attacker started another move");
    track->tracking = true;
    track->move = sample->move[side];
    track->frames = 1u;
    track->startup = sample->record[side][0];
    track->active = sample->record[side][1];
    track->recovery = sample->record[side][2];
    /* The last move's result is shown until the next move starts; this move
       has none until it connects. */
    frame_move[side].outcome = RECOMP_FRAME_DATA_NONE;
    frame_publish(side);
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: START s=%u move=%03x c=%u record=%u/%u/%u\n",
            side, track->move, frame_clock, track->startup, track->active, track->recovery);
}

static void frame_watch_start(unsigned attacker, unsigned defender, uint16_t move)
{
    FrameWatch *watch = &frame_watch;
    watch->active = true;
    watch->entered = false;
    watch->attacker = (uint8_t)attacker;
    watch->defender = (uint8_t)defender;
    watch->kind = 0u;
    watch->move = move;
    watch->frame0 = frame_clock;
    watch->attacker_free = watch->defender_free = 0u;
}

/* A contact by the attacker's tracked move starts (or, for another hit of the
   same move, restarts) a measurement. Damage with no tracked move behind it (a
   hazard, a throw's second half, a trade) spoils one armed for that defender. */
static void frame_contact(unsigned attacker, unsigned defender)
{
    if (frame_track[attacker].tracking) {
        frame_watch_start(attacker, defender, frame_track[attacker].move);
    } else if (frame_watch.active && frame_watch.defender == defender) {
        frame_watch_drop("contact outside a tracked move");
    }
}

/* The contact's result when it has no advantage: shown at once, and the
   measure ends. */
static void frame_watch_result(int outcome, const char *what)
{
    FrameWatch *watch = &frame_watch;
    RecompFrameDataMove *move = &frame_move[watch->attacker];
    if (move->valid && move->move == watch->move) {
        move->outcome = outcome;
        move->advantage = 0;
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x hit result: %s\n", watch->attacker, watch->move, what);
    watch->active = false;
}

/* A contact is classified on the frame after it by the defender's class: a
   guard leaves it in its guard-stun class (9), a hit in a hit class. The
   game flags the contact on the attacker (0x87ae92) one frame before the
   damage counter rises, but a guard raises the counter too, so the class is
   what tells them apart. No reaction at all is a whiff, which is not frame
   data. */
static void frame_watch_classify(const RecompFrameDataSample *sample)
{
    FrameWatch *watch = &frame_watch;
    if (!watch->active || watch->kind != 0u || frame_clock == watch->frame0) return;
    const unsigned state = sample->state[watch->defender];
    if (state == 9u) {
        watch->kind = 2u;
    } else if (frame_hit_stun(state)) {
        watch->kind = 1u;
    } else {
        frame_watch_drop("the hitbox met nothing");
        return;
    }
    watch->defender_move = sample->move[watch->defender];
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u %s with move %03x at frame %u\n", watch->attacker,
            watch->kind == 1u ? "hits" : "is guarded by", watch->move, watch->frame0);
    /* Thrown or launched (10, 11) or in a critical stun: the defender's recovery
       is not a stun to count, so there is no advantage to wait for. */
    if (watch->kind == 1u && (state == 10u || state == 11u))
        frame_watch_result(RECOMP_FRAME_DATA_KNOCKDOWN, "knocked down or thrown");
    else if (watch->kind == 1u && sample->critical[watch->defender] != 0u)
        frame_watch_result(RECOMP_FRAME_DATA_CRITICAL, "critical stun");
}

static void frame_watch_finish(void)
{
    FrameWatch *watch = &frame_watch;
    const int advantage = (int)watch->defender_free - (int)watch->attacker_free;
    RecompFrameDataMove *move = &frame_move[watch->attacker];
    if (move->valid && move->move == watch->move) {
        move->outcome = watch->kind == 1u ? RECOMP_FRAME_DATA_HIT : RECOMP_FRAME_DATA_GUARD;
        move->advantage = advantage;
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x advantage on %s %+d\n", watch->attacker,
            watch->move, watch->kind == 1u ? "hit" : "guard", advantage);
    watch->active = false;
}

static void frame_watch_tick(const RecompFrameDataSample *sample)
{
    FrameWatch *watch = &frame_watch;
    if (!watch->active) return;
    frame_watch_classify(sample);
    if (!watch->active) return;
    if (frame_clock - watch->frame0 > FRAME_WATCH_LIMIT) {
        frame_watch_drop("timed out");
        return;
    }
    const unsigned attacker_state = sample->state[watch->attacker];
    const unsigned defender_state = sample->state[watch->defender];
    if (watch->attacker_free == 0u && !frame_track[watch->attacker].tracking) {
        if (frame_free(attacker_state)) {
            watch->attacker_free = frame_clock > 0u ? frame_clock - 1u : 0u;
        } else if (frame_stunned(attacker_state)) {
            frame_watch_drop("attacker was struck");
            return;
        }
    }
    if (watch->defender_free == 0u) {
        const bool in_stun = watch->kind == 2u ? defender_state == 9u
            : watch->kind == 1u ? frame_hit_stun(defender_state) : defender_state >= 8u && defender_state <= 11u;
        if (frame_free(defender_state)) {
            /* The class changed during the previous frame's state update; the
               engine's frame for the change is that frame, not this sample. */
            if (watch->entered) watch->defender_free = frame_clock > 0u ? frame_clock - 1u : 0u;
        } else if (in_stun && (watch->kind == 0u || sample->move[watch->defender] == watch->defender_move)) {
            watch->entered = true;
        } else if (watch->kind == 1u && watch->entered && (defender_state == 12u || defender_state == 13u)) {
            /* A hit stun that ends on the floor: knocked down. */
            frame_watch_result(RECOMP_FRAME_DATA_KNOCKDOWN, "hit stun ended in a knockdown");
            return;
        } else if (frame_clock > watch->frame0) {
            /* The sample of the contact itself still shows the defender's old
               motion. After it, another class or another move is the
               defender acting for itself, or the reaction moving on. */
            frame_watch_drop("the defender left its reaction");
            return;
        }
    }
    if (watch->attacker_free != 0u && watch->defender_free != 0u && watch->kind != 0u)
        frame_watch_finish();
}

/* The side whose hitbox connected on a guarded hit: the side in an attack
   class, else the side the game flagged. */
static unsigned frame_connected_side(const RecompFrameDataSample *sample)
{
    const bool first = sample->connected[0] != 0u, second = sample->connected[1] != 0u;
    if (frame_attacking(sample->state[0]) && !frame_attacking(sample->state[1])) return 0u;
    if (frame_attacking(sample->state[1]) && !frame_attacking(sample->state[0])) return 1u;
    if (first != second) return first ? 0u : 1u;
    return 0xffu;
}

void recomp_frame_data_sample(const RecompFrameDataSample *sample)
{
    if (sample == NULL) return;
    if (!frame_active()) {
        frame_started = 0u;
        frame_damage_known = false;
        return;
    }
    ++frame_clock;
    for (unsigned side = 0u; side < 2u && frame_trace >= 2; ++side) {
        if (sample->started[side] != 0u || sample->state[side] != frame_trace_state[side] ||
            sample->connected[side] != 0u || sample->damage[side] != frame_damage[side])
            fprintf(stderr, "recomp frame data: c=%u s=%u started=%u move=%03x class=%u->%u record=%u/%u/%u dmg=%u conn=%u\n",
                frame_clock, side, sample->started[side], sample->move[side], frame_trace_state[side], sample->state[side],
                sample->record[side][0], sample->record[side][1], sample->record[side][2], sample->damage[side],
                sample->connected[side]);
        frame_trace_state[side] = sample->state[side];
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
            if (!track->tracking && attacking && sample->move[side] != frame_last_move[side])
                frame_begin(side, sample);
            else if (track->tracking)
                ++track->frames;
        }
        /* A start whose class is not an attack yet: the move is new when it is. */
        frame_last_move[side] = sample->started[side] != 0u && !attacking ? 0xffffu : sample->move[side];
    }
    frame_started = 0u;
    if (frame_damage_known) {
        /* The side whose damage counter rose was struck. */
        for (unsigned side = 0u; side < 2u; ++side)
            if (sample->damage[side] > frame_damage[side]) frame_contact(1u - side, side);
    }
    if (sample->connected[0] != 0u || sample->connected[1] != 0u) {
        const unsigned attacker = frame_connected_side(sample);
        if (attacker < 2u) {
            const unsigned side = 1u - attacker;
            if (!(sample->damage[side] > frame_damage[side])) frame_contact(attacker, side);
        }
    }
    for (unsigned side = 0u; side < 2u; ++side) frame_damage[side] = sample->damage[side];
    frame_damage_known = true;
    frame_watch_tick(sample);
}

/* The hooks: a move start sets its side's bit for the next hit pass; a hit
   pass reads the guest state either side of the game's own processing. Off,
   or online, each is only the game's own function. */
static void frame_move_start(void)
{
    if (!frame_active()) {
        sub_0010CCE0();
        return;
    }
    const uint32_t side = *recomp_memory_u32(recomp_runtime.registers.esp + 8u);
    sub_0010CCE0();
    if (side < 2u) frame_started |= (uint8_t)(1u << side);
}

static void frame_hit_pass(void)
{
    frame_follow_live();
    if (!frame_active()) {
        frame_started = 0u;
        frame_damage_known = false;
        sub_00107170();
        return;
    }
    RecompFrameDataSample sample;
    memset(&sample, 0, sizeof sample);
    for (unsigned side = 0u; side < 2u; ++side) {
        sample.move[side] = *recomp_memory_u16(FRAME_MOVE_ID + SIDE_STRIDE * side);
        sample.state[side] = *recomp_memory(FRAME_CLASS + SIDE_STRIDE * side, 1u);
        sample.started[side] = (frame_started & 1u << side) != 0u;
        frame_record(side, sample.move[side], sample.record[side]);
    }
    sub_00107170();
    for (unsigned side = 0u; side < 2u; ++side) {
        sample.connected[side] = *recomp_memory(FRAME_CONNECTED + SIDE_STRIDE * side, 1u);
        sample.critical[side] = *recomp_memory(CRITICAL + side, 1u) == 1u;
        sample.damage[side] = *recomp_memory_u16(FIGHTER_DAMAGE + SIDE_STRIDE * side);
    }
    recomp_frame_data_sample(&sample);
}

const RecompFrameDataMove *recomp_frame_data_move(unsigned side)
{
    return side < 2u ? &frame_move[side] : NULL;
}

static void frame_data_reset(void)
{
    memset(frame_track, 0, sizeof frame_track);
    memset(frame_move, 0, sizeof frame_move);
    frame_watch = (FrameWatch){0};
    frame_damage_known = false;
    frame_started = 0u;
    frame_last_move[0] = frame_last_move[1] = 0u;
}

typedef struct FrameDataState {
    FrameTracker track[2];
    RecompFrameDataMove move[2];
    FrameWatch watch;
    uint32_t clock;
    uint16_t damage[2], last_move[2];
    bool damage_known, live;
    uint8_t started;
} FrameDataState;

size_t recomp_frame_data_state_size(void) { return sizeof(FrameDataState); }

void recomp_frame_data_state_save(void *saved)
{
    FrameDataState *state = saved;
    memset(state, 0, sizeof *state);
    memcpy(state->track, frame_track, sizeof frame_track);
    memcpy(state->move, frame_move, sizeof frame_move);
    state->watch = frame_watch;
    state->clock = frame_clock;
    memcpy(state->damage, frame_damage, sizeof frame_damage);
    memcpy(state->last_move, frame_last_move, sizeof frame_last_move);
    state->damage_known = frame_damage_known;
    state->live = frame_live;
    state->started = frame_started;
}

void recomp_frame_data_state_restore(const void *saved)
{
    const FrameDataState *state = saved;
    memcpy(frame_track, state->track, sizeof frame_track);
    memcpy(frame_move, state->move, sizeof frame_move);
    frame_watch = state->watch;
    frame_clock = state->clock;
    memcpy(frame_damage, state->damage, sizeof frame_damage);
    memcpy(frame_last_move, state->last_move, sizeof frame_last_move);
    frame_damage_known = state->damage_known;
    frame_live = state->live;
    frame_started = state->started;
}

void recomp_frame_data_set_enabled(bool on)
{
    if (!on) frame_data_reset();
    frame_data_on = on;
    frame_data_sync();
}

void recomp_frame_data_set_online(bool online)
{
    /* The clock stops online, so nothing tracked before the switch is good after it. */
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
    const RecompFrameDataMove *move = side < 2u ? &frame_move[side] : NULL;
    if (move == NULL || !move->valid) {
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

/* The panel is lettered in the game's own text, as Sparring's info bar is.
   Each side is one row: its frames, then its result starting in a column a
   fixed distance along, so the result does not move as it comes and goes. */
static void frame_data_draw(void)
{
    frame_follow_live();
    if (!frame_active()) return;
    const uint8_t mode = *recomp_memory(BATTLE_MODE, 1u);
    if (!frame_data_online && mode != 9u && mode != 10u) return;
    if (!frame_move[0].valid && !frame_move[1].valid) return;

    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    const int line = recomp_hud_text_height(style.scale);
    /* The widest rows the panel usually shows set the columns, so a two-digit
       frame count or advantage does not move them; a longer row pushes the
       result along. Cache the three constant measurements once the font loads. */
    if (frame_width_cache_min < 0 || frame_width_cache_outcome < 0 ||
        frame_width_cache_space < 0 || frame_width_cache_scale != style.scale) {
        frame_width_cache_min = recomp_hud_text_width("P1  Startup 99  Active 9  Recovery 99", RECOMP_HUD_TEXT_LABEL, &style);
        frame_width_cache_outcome = recomp_hud_text_width("On Guard -99", RECOMP_HUD_TEXT_LABEL, &style);
        frame_width_cache_space = recomp_hud_text_width(" ", RECOMP_HUD_TEXT_LABEL, &style);
        frame_width_cache_scale = style.scale;
    }
    int frames_w = frame_width_cache_min;
    const int outcome_w = frame_width_cache_outcome;
    const int space_w = frame_width_cache_space;
    RecompFrameDataText text[2];
    for (unsigned side = 0u; side < 2u; ++side) {
        recomp_frame_data_text(side, &text[side]);
        const int w = recomp_hud_text_width(text[side].frames, RECOMP_HUD_TEXT_LABEL, &style);
        if (w > frames_w) frames_w = w;
    }
    if (line < 0 || frames_w < 0 || outcome_w < 0 || space_w < 0) return; /* the font is not loaded yet */

    const int left = (640 - (frames_w + FRAME_DATA_GAP + outcome_w)) / 2;
    for (unsigned side = 0u; side < 2u; ++side) {
        const int y = (frame_data_online ? FRAME_DATA_TOP_LIVE : FRAME_DATA_TOP) + (line + 2) * (int)side;
        recomp_hud_text_draw(text[side].frames, left, y, RECOMP_HUD_TEXT_LABEL, &style);
        if (text[side].outcome[0] == '\0') continue;
        /* The value follows its label by one space, not the widest result's width. */
        const int result_w = recomp_hud_text_width(text[side].outcome, RECOMP_HUD_TEXT_LABEL, &style) +
            space_w +
            recomp_hud_text_width(text[side].value, text[side].tone, &style);
        recomp_hud_text_row(text[side].outcome, text[side].value, left + frames_w + FRAME_DATA_GAP, y,
            result_w, text[side].tone, &style);
    }
}

/* The panel's text callback runs only while the panel is on and offline, so
   an off panel (and online play) leaves the game's list flush alone. */
static void frame_data_sync(void)
{
    if (frame_data_on) recomp_hud_text_add_draw(frame_data_draw);
    else recomp_hud_text_remove_draw(frame_data_draw);
}

void recomp_frame_data_install(void)
{
    frame_data_reset();
    frame_clock = 0u;
    frame_damage[0] = frame_damage[1] = 0u;
    frame_trace_state[0] = frame_trace_state[1] = 0u;
    frame_live = false;
    frame_width_cache_scale = -1.0f;
    frame_width_cache_min = frame_width_cache_outcome = frame_width_cache_space = -1;
    const char *trace = getenv("RECOMP_FRAME_DATA_TRACE");
    frame_trace = trace != NULL ? atoi(trace) : 0;
    frame_data_sync();
}

RecompFunction recomp_frame_data_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case FRAME_MOVE_START: return frame_move_start;
    case FRAME_HIT_PASS: return frame_hit_pass;
    default: return NULL;
    }
}
