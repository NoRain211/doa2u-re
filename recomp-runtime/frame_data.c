/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_data_internal.h"
#include "frame_meter.h"
#include "live_session.h"
#include "overlay_hud.h"

#include <math.h>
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
   next hit pass) mark the exact clock on which fighter_states_update first lets
   that fighter act, so advantage = defender_free - attacker_free with no offset.
   Nothing here writes guest memory. */
enum {
    BATTLE_MODE = 0x0087cfa0u,
    PAUSE_MENU_OPEN = 0x0087ae02u, /* g_pause_menu_open */

    FRAME_MOVE_ID = 0x0087ae62u,
    FRAME_PAIRED = 0x0087ae66u,
    FRAME_CLASS = 0x0087ae67u,
    FRAME_CROUCHING = 0x0087ae68u,    /* g_fighter_crouching (+0x94 side): written by motion_script_step (0xe90c0) */
    FRAME_AIRBORNE = 0x0087ae6au,     /* g_fighter_airborne (+0x94 side): written by motion_script_start/step */
    FRAME_NEW_MOTION = 0x0087ae70u,
    FRAME_HIT_OVERLAP = 0x0087ae72u,
    FRAME_ACTIONABLE = 0x0087ae7cu,
    FRAME_FACING_AWAY = 0x00df38b0u,  /* g_fighter_facing_away (+side): written by fighter_facing_away_check (0x10d0a0) */
    FRAME_CRITICAL = 0x00df38c0u,     /* g_fighter_critical_stun (+side): written by critical stun handlers (0x1124f0) */
    FRAME_CRIT_TAKEN = 0x00df38d8u,   /* g_fighter_critical_damage_taken (+2*side): written on critical hit */
    FRAME_COUNTER = 0x00df3c30u,      /* g_fighter_counter_level (+side): written by fighter_hit_reaction_select (0x112be0) */
    FRAME_CRIT_LIMIT = 0x00df3c70u,   /* g_fighter_critical_damage_limit (+2*side): written on critical stun enter */
    FRAME_COMBO_DAMAGE = 0x00df4a04u, /* g_combo_damage (+4*defender): updated by combo damage handler (0x119420) */
    FRAME_INFO_DAMAGE = 0x008a61ccu,  /* g_fighter_info_damage (+0x14*side): written by 0x10d780 & fighter_hit_damage_apply (0x1159f0) */
    FRAME_INFO_SCALE = 0x008a61d0u,   /* g_fighter_info_damage_scale (+0x14*side): f32 written by fighter_hit_damage_apply (0x1159f0) */
    FRAME_INFO_STRIDE = 0x14u,
    FRAME_FIGHTER_STRIDE = 0x94u,
    FRAME_BANK = 0x0087ae51u,
    FRAME_BANK_LIMIT = 4u,         /* g_character_data_sections holds 4 character slots */
    FRAME_SECTIONS = 0x008a3cf8u,
    FRAME_SECTION_MOVES = 0u,      /* 8 bytes per move: hit slot byte at +4 */
    FRAME_SECTION_HITS = 2u,       /* 0x24 bytes per hit slot: category +0x18, flags +0x1a, priority +0x1e, base dmg +0x23 */
    FRAME_HIT_STRIDE = 0x24u,
    FRAME_HIT_PRIORITY = 0x1eu,
    FRAME_NO_HIT_SLOT = 0xffu,
    FRAME_MOVE_SECTION = 0x14u,    /* 12 bytes per move id: startup, active, recovery, ... */
    FRAME_MOVE_LIMIT = 0x400u,     /* bounds section 0x14 reads, matching hold_feedback.c */
    FRAME_HOLD_FIRST = 0x6du,
    FRAME_HOLD_LAST = 0x72u,
    FRAME_PLAIN_HIT_LIMIT = 0xeeu, /* class 9 < 0xee: plain hit stun (0x114460); >= 0xee: launch/KND */
    FRAME_WATCH_LIMIT = 240u,
    GAME_MODE_STATE = 0x008a56d0u,    /* 5 while inside a match (game_mode_match_update) */
    BATTLE_STATE = 0x00878394u,       /* 2 during active fighting (battle_sim_task) */
    TASKS_SUSPENDED = 0x008783c9u,    /* non-zero while paused / frozen */
    SPARRING_MENU_OPEN = 0x00eb8672u, /* non-zero while Sparring's own settings menu is open */
    FRAME_MOVE_START = 0x0010cce0u,
    FRAME_HIT_PASS = 0x00107170u,
    FRAME_FIGHT_RESET = 0x001112e0u,
};

extern void sub_0010CCE0(void);
extern void sub_00107170(void);
extern void sub_001112E0(void);

typedef struct FrameMoveMeta {
    uint16_t damage;
    uint8_t category;
    uint8_t kind;
    uint8_t tracking;
    bool has_priority;
    uint8_t priority;
} FrameMoveMeta;

typedef struct FrameStartedMove {
    bool valid;
    uint8_t state;
    uint16_t move;
    uint16_t record[3];
    FrameMoveMeta meta;
} FrameStartedMove;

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

/* All simulation-tracked state lives in one struct so rollback save/restore is
   a single atomic memcpy and no tracked field can ever be omitted. */
typedef struct FrameDataState {
    FrameTracker track[2];
    RecompFrameLiveSide live_side[2];
    RecompFrameDataMove move[2];
    uint32_t move_seq[2];
    uint32_t next_seq;
    FrameWatch watch[2];
    uint32_t clock;
    uint16_t last_move[2];
    FrameStartedMove started[2];
    bool move_hit[2]; /* the current move has connected, so info damage is its own */
    bool live; /* the last hit pass or present ran in a Live rollback fight */
} FrameDataState;

static FrameDataState fd;
static bool frame_data_on, frame_data_online;
static int frame_trace; /* RECOMP_FRAME_DATA_TRACE, read at install: 1 events, 2 every sample too */
static uint8_t frame_trace_state[2];

/* The hooks and the sample do nothing unless the panel is on, and logged on to
   DOA ONLINE only in a Live fight on rollback: they read guest memory every
   frame. A fight the game keeps on its own lockstep shows nothing. */
bool recomp_frame_data_is_online(void) { return frame_data_online; }
static bool frame_active(void) { return frame_data_on && (!frame_data_online || recomp_live_rollback_active()); }
static void frame_data_reset(void);
static void frame_clear_started(void);

static void frame_follow_live(void)
{
    const bool live = frame_data_online && recomp_live_rollback_active();
    if (live != fd.live) frame_data_reset();
    fd.live = live;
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

bool recomp_frame_data_panel_visible(void)
{
    return frame_active() && frame_in_tracked_fight() &&
        !recomp_overlay_hud_hidden() &&
        *recomp_memory(PAUSE_MENU_OPEN, 1u) == 0u &&
        *recomp_memory(SPARRING_MENU_OPEN, 1u) == 0u;
}

RecompFramePresentStatus recomp_frame_data_present_poll(void)
{
    frame_follow_live();
    if (!frame_active()) return RECOMP_FRAME_PRESENT_RESET;
    if (!frame_in_tracked_match()) {
        frame_data_reset();
        return RECOMP_FRAME_PRESENT_RESET;
    }
    return recomp_frame_data_panel_visible() ? RECOMP_FRAME_PRESENT_SHOW : RECOMP_FRAME_PRESENT_HIDE;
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

static uint32_t frame_char_section(unsigned side, bool follow_paired, unsigned section)
{
    const unsigned data_side = follow_paired &&
        *recomp_memory(FRAME_PAIRED + FRAME_FIGHTER_STRIDE * side, 1u) == 1u ? side ^ 1u : side;
    const uint32_t bank = *recomp_memory(FRAME_BANK + FRAME_FIGHTER_STRIDE * data_side, 1u);
    if (bank >= FRAME_BANK_LIMIT) return 0u;
    return *recomp_memory_u32(FRAME_SECTIONS + (bank * 0x21u + section) * 4u);
}

/* The game's own frame values for a move: character data section 0x14, a
   12-byte record per move id (fighter_move_frames_load 0x1098c0 loads record
   +0, +2 and +4 into 0x87d490, 0x87d568 and 0x87ae04). */
static bool frame_record(unsigned side, uint16_t move, uint16_t out[3])
{
    out[0] = out[1] = out[2] = 0u;
    if (move == 0u || move >= FRAME_MOVE_LIMIT) return false;
    const uint32_t table = frame_char_section(side, true, FRAME_MOVE_SECTION);
    if (table == 0u) return false;
    const uint64_t record = (uint64_t)table + (uint64_t)move * 12u;
    if (!frame_in_ram(record, 6u)) return false;
    for (unsigned i = 0u; i < 3u; ++i) out[i] = *recomp_memory_u16((uint32_t)record + 2u * i);
    return out[0] != 0u || out[1] != 0u || out[2] != 0u;
}

/* Move metadata from the character's section 0 (hit slot) and section 2
   (attack category 0..5 at +0x18, circular/tracking flags at +0x1a >> 2,
   strike priority byte at +0x1e, and base damage byte at +0x23). All pointers
   are validated against guest RAM. */
static FrameMoveMeta frame_move_meta(unsigned side, uint16_t move, uint8_t state)
{
    FrameMoveMeta meta = {0u, (uint8_t)RECOMP_MOVE_CAT_NONE, RECOMP_MOVE_KIND_NONE, RECOMP_MOVE_TRACKING_NONE, false, 0u};
    if (state == 2u || state == 3u) meta.kind = RECOMP_MOVE_KIND_STRIKE;
    else if (state == 16u || state == 4u) meta.kind = RECOMP_MOVE_KIND_THROW;
    else if (state == 5u || state == 6u) {
        meta.kind = RECOMP_MOVE_KIND_HOLD;
        if (move >= FRAME_HOLD_FIRST && move <= FRAME_HOLD_LAST) {
            /* DOA2 holds are High, Mid Punch, Mid Kick and Low (no P/K split on High/Low). */
            static const uint8_t hold_cat[6] = {
                RECOMP_MOVE_CAT_HIGH, RECOMP_MOVE_CAT_HIGH,
                RECOMP_MOVE_CAT_MID_P, RECOMP_MOVE_CAT_MID_K,
                RECOMP_MOVE_CAT_LOW, RECOMP_MOVE_CAT_LOW,
            };
            meta.category = hold_cat[move - FRAME_HOLD_FIRST];
        }
        return meta;
    } else if (state == 14u) meta.kind = RECOMP_MOVE_KIND_DOWN_ATTACK;
    else return meta;

    if (move == 0u || move >= FRAME_MOVE_LIMIT) return meta;
    const uint32_t sec0 = frame_char_section(side, true, FRAME_SECTION_MOVES);
    const uint32_t sec2 = frame_char_section(side, false, FRAME_SECTION_HITS);
    if (sec0 == 0u || sec2 == 0u) return meta;
    const uint64_t slot_addr = (uint64_t)sec0 + 4u + (uint64_t)move * 8u;
    if (!frame_in_ram(slot_addr, 1u)) return meta;
    const uint8_t slot = *recomp_memory((uint32_t)slot_addr, 1u);
    if (slot == FRAME_NO_HIT_SLOT) return meta;
    const uint64_t hit_addr = (uint64_t)sec2 + (uint64_t)slot * FRAME_HIT_STRIDE;
    if (!frame_in_ram(hit_addr, FRAME_HIT_STRIDE)) return meta;
    if (meta.kind == RECOMP_MOVE_KIND_STRIKE || meta.kind == RECOMP_MOVE_KIND_DOWN_ATTACK) {
        const uint16_t cat = *recomp_memory_u16((uint32_t)hit_addr + 0x18u);
        if (cat < 6u) meta.category = (uint8_t)cat;
        const uint8_t flags = *recomp_memory((uint32_t)hit_addr + 0x1au, 1u);
        meta.tracking = (flags >> 2) != 0u ? RECOMP_MOVE_TRACKING_YES : RECOMP_MOVE_TRACKING_NO;
        meta.damage = *recomp_memory((uint32_t)hit_addr + 0x23u, 1u);
        if (meta.kind == RECOMP_MOVE_KIND_STRIKE) {
            meta.has_priority = true;
            meta.priority = *recomp_memory((uint32_t)hit_addr + FRAME_HIT_PRIORITY, 1u);
        }
    }
    return meta;
}

static void frame_read_info_damage(unsigned side, uint16_t *damage, uint16_t *pct)
{
    const uint16_t info_dmg = *recomp_memory_u16(FRAME_INFO_DAMAGE + FRAME_INFO_STRIDE * side);
    if (info_dmg != 0u) *damage = info_dmg;
    float scale_f = 0.0f;
    memcpy(&scale_f, recomp_memory(FRAME_INFO_SCALE + FRAME_INFO_STRIDE * side, 4u), 4u);
    if (scale_f > 0.0f && scale_f < 10.0f) *pct = (uint16_t)lrintf(scale_f * 100.0f);
}

static uint8_t frame_fighter_status(uint8_t state, uint8_t crouching, uint8_t airborne)
{
    if (state == 12u || state == 15u) return RECOMP_FIGHTER_STATUS_DOWNED;
    if (airborne != 0u) return RECOMP_FIGHTER_STATUS_AIRBORNE;
    if (state == 7u) return RECOMP_FIGHTER_STATUS_GUARDING;
    if (state == 8u) return RECOMP_FIGHTER_STATUS_CRITICAL_STUN;
    if (state == 9u) return RECOMP_FIGHTER_STATUS_HIT_STUN;
    if (state == 10u) return RECOMP_FIGHTER_STATUS_THROWN;
    if (state == 11u) return RECOMP_FIGHTER_STATUS_HELD;
    if (state == 4u || state == 16u) return RECOMP_FIGHTER_STATUS_THROW;
    if (state == 5u || state == 6u) return RECOMP_FIGHTER_STATUS_HOLD;
    return crouching != 0u ? RECOMP_FIGHTER_STATUS_CROUCHING : RECOMP_FIGHTER_STATUS_STANDING;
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

static uint32_t frame_set_move(unsigned side, uint16_t move_id, const uint16_t record[3],
    FrameMoveMeta meta, uint16_t damage_pct)
{
    if (++fd.next_seq == 0u) fd.next_seq = 1u;
    RecompFrameDataMove *move = &fd.move[side];
    /* A move with no frame record (frame_record) shows nothing rather than zeros. */
    move->valid = record[0] != 0u || record[1] != 0u || record[2] != 0u;
    move->move = move_id;
    move->startup = record[0];
    move->active = record[1];
    move->recovery = record[2];
    move->has_priority = meta.has_priority;
    move->priority = meta.has_priority ? meta.priority : 0u;
    move->damage = meta.damage;
    move->damage_pct = damage_pct != 0u ? damage_pct : (meta.damage != 0u ? 100u : 0u);
    move->move_kind = meta.kind;
    move->move_category = meta.kind != RECOMP_MOVE_KIND_NONE && meta.category <= RECOMP_MOVE_CAT_LOW
        ? meta.category : (uint8_t)RECOMP_MOVE_CAT_NONE;
    move->tracking = meta.tracking;
    /* The last move's result is shown until the next move starts; this move
       has none until it connects. */
    move->outcome = RECOMP_FRAME_DATA_NONE;
    move->advantage = 0;
    move->counter = RECOMP_FRAME_DATA_COUNTER_NORMAL;
    fd.move_seq[side] = fd.next_seq;
    return fd.next_seq;
}

/* A measurement that no longer means what it was started for is dropped, not
   finished: the panel keeps the move's frames and shows no result. */
static void frame_watch_drop(FrameWatch *watch, const char *why)
{
    if (!watch->active) return;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u move %03x dropped at frame %u: %s\n",
            watch->attacker, watch->move, fd.clock, why);
    watch->active = false;
}

static RecompFrameDataCounter frame_counter_tag(uint8_t level)
{
    return level == 1u ? RECOMP_FRAME_DATA_COUNTER_HCH
        : level == 2u || level == 4u ? RECOMP_FRAME_DATA_COUNTER_CH
        : RECOMP_FRAME_DATA_COUNTER_NORMAL;
}

static void frame_set_result(unsigned attacker, uint16_t move_id, uint32_t seq, RecompFrameDataOutcome outcome,
    RecompFrameDataCounter counter, const char *what)
{
    RecompFrameDataMove *move = &fd.move[attacker];
    if (move->valid && fd.move_seq[attacker] == seq && move->move == move_id) {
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
    FrameTracker *track = &fd.track[side];
    if (!track->tracking) return;
    track->tracking = false;
    FrameWatch *watch = &fd.watch[side];
    if (watch->active && watch->seq == track->seq && !watch->attacker_done) {
        /* The move ended during the previous frame's state update; this sample
           is the first clock on which fighter_states_update lets the attacker
           act. A move interrupted into a reaction (a trade or hold) has no advantage. */
        if (frame_free(state)) {
            watch->attacker_done = true;
            watch->attacker_free = fd.clock;
        } else if (frame_reaction(state)) {
            frame_watch_drop(watch, "attacker was struck out of the move");
        }
    }
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: END s=%u move=%03x c=%u frames=%u record=%u/%u/%u\n", side,
            track->move, fd.clock, track->frames, track->startup, track->active, track->recovery);
}

static void frame_begin(unsigned side, const RecompFrameDataSample *sample)
{
    FrameTracker *track = &fd.track[side];
    /* Starting a new move replaces this side's row, so any earlier watch for
       this attacker can no longer apply to it (even for the same move id). */
    if (fd.watch[side].active)
        frame_watch_drop(&fd.watch[side], "attacker started another move");
    const FrameMoveMeta meta = {
        sample->move_damage[side], sample->move_category[side],
        sample->move_kind[side], sample->tracking[side],
        sample->has_priority[side] != 0u,
        sample->has_priority[side] != 0u ? sample->priority[side] : 0u,
    };
    const uint32_t seq = frame_set_move(side, sample->move[side], sample->record[side],
        meta, 0u);
    track->tracking = true;
    track->state = sample->state[side];
    track->move = sample->move[side];
    track->frames = 1u;
    track->startup = sample->record[side][0];
    track->active = sample->record[side][1];
    track->recovery = sample->record[side][2];
    track->has_priority = meta.has_priority;
    track->priority = meta.priority;
    track->seq = seq;
    fd.move_hit[side] = false;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: START s=%u move=%03x cls=%u c=%u record=%u/%u/%u pri=%d\n",
            side, track->move, track->state, fd.clock, track->startup, track->active, track->recovery,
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
    FrameWatch *watch = &fd.watch[attacker];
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
    watch->frame0 = fd.clock;
    watch->attacker_free = ended_free ? fd.clock : 0u;
    watch->defender_free = 0u;
    if (frame_trace >= 1)
        fprintf(stderr, "recomp frame data: side %u %s with move %03x at frame %u (def move=%03x cls=%u counter=%u)\n",
            attacker, kind == 1u ? "hits" : "is guarded by", track->move, fd.clock, def_move, state,
            sample->counter[defender]);
}

static void frame_watch_finish(FrameWatch *watch)
{
    const int advantage = (int)(watch->defender_free - watch->attacker_free);
    RecompFrameDataMove *move = &fd.move[watch->attacker];
    if (move->valid && fd.move_seq[watch->attacker] == watch->seq && move->move == watch->move) {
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
    if (fd.clock == watch->frame0) return; /* impact frame: new_motion has not cleared actionable yet */
    if (fd.clock - watch->frame0 > FRAME_WATCH_LIMIT) {
        frame_watch_drop(watch, "timed out");
        return;
    }
    const unsigned attacker_state = sample->state[watch->attacker];
    const unsigned defender_state = sample->state[watch->defender];
    const uint16_t defender_move = sample->move[watch->defender];
    if (!watch->attacker_done && !fd.track[watch->attacker].tracking) {
        if (frame_free(attacker_state)) {
            watch->attacker_done = true;
            watch->attacker_free = fd.clock;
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
            watch->defender_free = fd.clock;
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
    const FrameTracker *track = &fd.track[side];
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
    ++fd.clock;
    for (unsigned side = 0u; side < 2u && frame_trace >= 2; ++side) {
        if (sample->started[side] != 0u || sample->state[side] != frame_trace_state[side] ||
            sample->new_motion[side] != 0u || sample->hit_overlap[side] != 0u || sample->actionable[side] != 0u)
            fprintf(stderr, "recomp frame data: c=%u s=%u started=%u move=%03x cls=%u->%u new=%u ovl=%u act=%u ctr=%u rec=%u/%u/%u\n",
                fd.clock, side, sample->started[side], sample->move[side], frame_trace_state[side], sample->state[side],
                sample->new_motion[side], sample->hit_overlap[side], sample->actionable[side], sample->counter[side],
                sample->record[side][0], sample->record[side][1], sample->record[side][2]);
        frame_trace_state[side] = sample->state[side];
    }

    for (unsigned side = 0u; side < 2u; ++side) {
        RecompFrameLiveSide *live = &fd.live_side[side];
        const unsigned opp = 1u - side;
        live->status = frame_fighter_status(sample->state[side], sample->crouching[side], sample->airborne[side]);
        live->facing = sample->facing_away[side] != 0u ? 1u : 0u;
        live->crit_damage = sample->crit_damage[side];
        live->crit_limit = sample->crit_limit[side];
        if (sample->combo_damage[side] > 0u) {
            live->combo_damage = sample->combo_damage[side];
            if (live->combo_damage > live->max_combo) live->max_combo = live->combo_damage;
        }
        /* Refresh damage & revision % when a hit updates g_fighter_info_damage.
           A lone first hit sets g_fighter_info_damage before a multi-hit combo
           populates g_combo_damage, so use it as single-hit combo_damage.
           Info damage keeps the last hit's value, so a new move only takes it
           once that move connects (frame_begin clears move_hit). */
        if (sample->hit_overlap[side] != 0u ||
            (sample->new_motion[opp] != 0u && frame_reaction(sample->state[opp])))
            fd.move_hit[side] = true;
        if (fd.move[side].valid && sample->hit_damage[side] > 0u && fd.move_hit[side]) {
            fd.move[side].damage = sample->hit_damage[side];
            if (sample->hit_pct[side] > 0u) fd.move[side].damage_pct = sample->hit_pct[side];
            if (sample->combo_damage[side] == 0u && sample->new_motion[opp] != 0u &&
                sample->state[opp] != 7u && frame_reaction(sample->state[opp])) {
                live->combo_damage = sample->hit_damage[side];
                if (live->combo_damage > live->max_combo) live->max_combo = live->combo_damage;
            }
        }
    }

    const FrameTracker before[2] = {fd.track[0], fd.track[1]};
    for (unsigned side = 0u; side < 2u; ++side) {
        FrameTracker *track = &fd.track[side];
        const unsigned state = sample->state[side];
        const bool attacking = frame_attacking(state);
        if (sample->started[side] != 0u) {
            frame_finish(side, state);
            if (attacking) frame_begin(side, sample);
        } else {
            if (track->tracking && (sample->move[side] != track->move || !attacking))
                frame_finish(side, state);
            /* A move id the game set without fighter_move_start is a start too. */
            if (!track->tracking && attacking && sample->move[side] != fd.last_move[side]) {
                frame_begin(side, sample);
            } else if (track->tracking) {
                track->state = (uint8_t)state;
                ++track->frames;
            }
        }
        /* A start whose class is not an attack yet: the move is new when it is. */
        fd.last_move[side] = sample->started[side] != 0u && !attacking ? 0xffffu : sample->move[side];
    }

    /* Resolve contacts started this frame by fighter_interaction_resolve. */
    for (unsigned defender = 0u; defender < 2u; ++defender) {
        const unsigned attacker = 1u - defender;
        if (sample->new_motion[defender] == 0u || !frame_reaction(sample->state[defender])) continue;
        fd.move_hit[attacker] = true; /* a move started this sample connected */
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
            if (fd.watch[attacker].active)
                frame_watch_drop(&fd.watch[attacker], throw_catch ? "throw connected" : "hold connected");
            uint16_t catch_move = before[attacker].move;
            uint32_t catch_seq = before[attacker].seq;
            if ((throw_catch && start_throw) || (hold_catch && start_hold)) {
                const FrameMoveMeta meta = {
                    sample->started_damage[attacker], sample->started_category[attacker],
                    sample->started_kind[attacker], sample->started_tracking[attacker],
                    false, 0u,
                };
                catch_seq = frame_set_move(attacker, sample->started_move[attacker],
                    sample->started_record[attacker], meta, 0u);
                catch_move = sample->started_move[attacker];
            }
            frame_set_result(attacker, catch_move, catch_seq, RECOMP_FRAME_DATA_KNOCKDOWN,
                frame_counter_tag(sample->counter[defender]), throw_catch ? "throw connected" : "hold connected");
            continue;
        }
        const FrameTracker *now = &fd.track[attacker];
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
        if (fd.watch[attacker].active && !fd.watch[attacker].defender_done) {
            /* A new reaction on the defender outside the tracked move (e.g. a
               wall splat or stage hazard) ends any in-progress advantage watch. */
            if (fd.watch[attacker].kind == 1u &&
                frame_knockdown_reaction(sample->state[defender], sample->move[defender])) {
                frame_set_result(attacker, fd.watch[attacker].move, fd.watch[attacker].seq,
                    RECOMP_FRAME_DATA_KNOCKDOWN, fd.watch[attacker].counter, "hit stun ended in a knockdown");
                fd.watch[attacker].active = false;
            } else {
                frame_watch_drop(&fd.watch[attacker], "contact outside a tracked move");
            }
        }
    }

    for (unsigned side = 0u; side < 2u; ++side)
        frame_watch_tick(&fd.watch[side], sample);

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

/* The hooks: a move start records its side for the next hit pass; a hit pass
   reads the guest state in Sparring/Training or Live rollback after
   fighter_interaction_resolve; battle_fight_state_reset clears tracked state
   on fight start and Sparring reset. Outside active tracked fights, each is
   only the game's own function. */
static void frame_clear_started(void)
{
    memset(fd.started, 0, sizeof fd.started);
    fd.started[0].meta.category = fd.started[1].meta.category = (uint8_t)RECOMP_MOVE_CAT_NONE;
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
        FrameStartedMove *st = &fd.started[side];
        memset(st, 0, sizeof *st);
        st->valid = true;
        st->state = state;
        st->move = move;
        st->meta.category = (uint8_t)RECOMP_MOVE_CAT_NONE;
        if (frame_attacking(state)) {
            frame_record(side, move, st->record);
            st->meta = frame_move_meta(side, move, state);
        }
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
    memset(sample.move_category, 0xff, sizeof sample.move_category);
    memset(sample.started_category, 0xff, sizeof sample.started_category);
    for (unsigned side = 0u; side < 2u; ++side) {
        const uint32_t stride = FRAME_FIGHTER_STRIDE * side;
        sample.move[side] = *recomp_memory_u16(FRAME_MOVE_ID + stride);
        sample.state[side] = *recomp_memory(FRAME_CLASS + stride, 1u);
        sample.crouching[side] = *recomp_memory(FRAME_CROUCHING + stride, 1u);
        sample.airborne[side] = *recomp_memory(FRAME_AIRBORNE + stride, 1u);
        sample.new_motion[side] = *recomp_memory(FRAME_NEW_MOTION + stride, 1u);
        sample.hit_overlap[side] = *recomp_memory(FRAME_HIT_OVERLAP + stride, 1u);
        sample.actionable[side] = *recomp_memory(FRAME_ACTIONABLE + stride, 1u);
        if (fd.started[side].valid) {
            const FrameStartedMove *st = &fd.started[side];
            sample.started[side] = 1u;
            sample.started_state[side] = st->state;
            sample.started_move[side] = st->move;
            memcpy(sample.started_record[side], st->record, sizeof sample.started_record[side]);
            sample.started_damage[side] = st->meta.damage;
            sample.started_category[side] = st->meta.category;
            sample.started_kind[side] = st->meta.kind;
            sample.started_tracking[side] = st->meta.tracking;
        }
        if (frame_attacking(sample.state[side])) {
            frame_record(side, sample.move[side], sample.record[side]);
            const FrameMoveMeta meta = frame_move_meta(side, sample.move[side], sample.state[side]);
            sample.move_category[side] = meta.category;
            sample.move_kind[side] = meta.kind;
            sample.tracking[side] = meta.tracking;
            sample.move_damage[side] = meta.damage;
            sample.has_priority[side] = meta.has_priority ? 1u : 0u;
            sample.priority[side] = meta.priority;
        }
        frame_read_info_damage(side, &sample.hit_damage[side], &sample.hit_pct[side]);
    }
    /* The hit pass may start a move; that bit belongs to the next sample. */
    frame_clear_started();
    sub_00107170();
    for (unsigned side = 0u; side < 2u; ++side) {
        const unsigned opp = 1u - side;
        sample.counter[side] = *recomp_memory(FRAME_COUNTER + side, 1u);
        sample.facing_away[side] = *recomp_memory(FRAME_FACING_AWAY + side, 1u);
        sample.combo_damage[side] = *recomp_memory_u16(FRAME_COMBO_DAMAGE + 4u * opp);
        if (*recomp_memory(FRAME_CRITICAL + opp, 1u) == 1u) {
            sample.crit_damage[side] = *recomp_memory_u16(FRAME_CRIT_TAKEN + 2u * opp);
            sample.crit_limit[side] = *recomp_memory_u16(FRAME_CRIT_LIMIT + 2u * opp);
        }
        frame_read_info_damage(side, &sample.hit_damage[side], &sample.hit_pct[side]);
    }
    recomp_frame_data_sample(&sample);
}

static void frame_fight_reset(void)
{
    sub_001112E0();
    if (frame_active()) frame_data_reset();
}

const RecompFrameDataMove *recomp_frame_data_move(unsigned side)
{
    return side < 2u ? &fd.move[side] : NULL;
}

const RecompFrameLiveSide *recomp_frame_data_live_side(unsigned side)
{
    return side < 2u ? &fd.live_side[side] : NULL;
}

uint32_t recomp_frame_data_clock(void) { return fd.clock; }

/* Simulation-only reset (also called by frame_fight_reset during rollback
   resimulation): keeps host view state and published snapshot untouched so a
   rollback resim never flickers the HUD or releases an active F5 lock. */
static void frame_data_reset(void)
{
    const uint32_t next_seq = fd.next_seq;
    const bool live = fd.live;
    memset(&fd, 0, sizeof fd);
    fd.next_seq = next_seq;
    fd.live = live;
    fd.move[0].move_category = fd.move[1].move_category = (uint8_t)RECOMP_MOVE_CAT_NONE;
    fd.started[0].meta.category = fd.started[1].meta.category = (uint8_t)RECOMP_MOVE_CAT_NONE;
    frame_trace_state[0] = frame_trace_state[1] = 0u;
    recomp_frame_meter_reset();
}

size_t recomp_frame_data_state_size(void) { return sizeof(FrameDataState); }
void recomp_frame_data_state_save(void *saved) { memcpy(saved, &fd, sizeof fd); }
void recomp_frame_data_state_restore(const void *saved) { memcpy(&fd, saved, sizeof fd); }

void recomp_frame_data_set_enabled(bool on)
{
    if (!on) {
        frame_data_reset();
        recomp_frame_data_view_reset();
    }
    frame_data_on = on;
    recomp_frame_data_view_sync(frame_data_on);
}

void recomp_frame_data_set_online(bool online)
{
    /* The clock stops online outside rollback, so nothing tracked before the switch is good after it. */
    if (online != frame_data_online) {
        frame_data_reset();
        recomp_frame_data_view_reset();
    }
    frame_data_online = online;
    recomp_frame_data_view_sync(frame_data_on);
}

void recomp_frame_data_install(void)
{
    fd.next_seq = 0u;
    fd.live = false;
    frame_data_reset();
    const char *trace = getenv("RECOMP_FRAME_DATA_TRACE");
    frame_trace = trace != NULL ? atoi(trace) : 0;
    recomp_frame_data_view_install(frame_data_on);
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
