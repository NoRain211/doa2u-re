/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_meter.h"

#include <limits.h>
#include <string.h>

_Static_assert(RECOMP_FRAME_METER_FRAMES == RECOMP_OVERLAY_METER_FRAMES,
    "frame meter and overlay snapshot frame counts must match");

static RecompMeterPhase rows[2][RECOMP_FRAME_METER_FRAMES];
static unsigned length, free_run;
static bool frozen;

/* Summary state kept across the whole exchange, including past the 80-frame
   bar cap. */
static struct {
    unsigned frames;
    bool has_attacker;
    unsigned attacker;
    unsigned start_a;
    unsigned startup;
    bool startup_done;
    bool attacker_done;
    bool attacker_free_ok;
    bool cancelled;
    unsigned free_a;
    RecompMeterPhase prev_a;
    enum {
        STUN_WAIT_CLEAR = 0, /* skipping a stun already active at start_a */
        STUN_WAIT_START,     /* waiting for a new defender stun by free_a */
        STUN_ACTIVE,         /* defender is in this move's stun */
        STUN_DONE,           /* defender left stun at free_d */
        STUN_NONE,           /* whiff: no new stun began by free_a */
    } def_state;
    unsigned free_d;
} summary_track;

static bool attacking(RecompMeterPhase p)
{
    return p == RECOMP_METER_STARTUP || p == RECOMP_METER_ACTIVE || p == RECOMP_METER_RECOVERY;
}

static bool stunned(RecompMeterPhase p)
{
    return p == RECOMP_METER_HIT_STUN || p == RECOMP_METER_GUARD_STUN || p == RECOMP_METER_KNOCKDOWN;
}

static void track_frame(RecompMeterPhase p1, RecompMeterPhase p2)
{
    if (summary_track.frames >= (unsigned)INT_MAX) return;
    const RecompMeterPhase p[2] = {p1, p2};
    /* The summarized move has scrolled off the bars: the next move to start in
       this long stun combo is summarized instead. */
    if (summary_track.attacker_done && summary_track.frames - summary_track.start_a >= RECOMP_FRAME_METER_FRAMES &&
        (p1 == RECOMP_METER_STARTUP || p2 == RECOMP_METER_STARTUP)) {
        const unsigned frames = summary_track.frames;
        memset(&summary_track, 0, sizeof summary_track);
        summary_track.frames = frames;
    }
    const unsigned f = summary_track.frames++;
    if (!summary_track.has_attacker) {
        if (p[0] == RECOMP_METER_STARTUP) summary_track.attacker = 0u;
        else if (p[1] == RECOMP_METER_STARTUP) summary_track.attacker = 1u;
        else return;
        summary_track.has_attacker = true;
        summary_track.start_a = f;
        summary_track.startup = 1u;
        summary_track.prev_a = RECOMP_METER_STARTUP;
        const RecompMeterPhase pd = p[1u - summary_track.attacker];
        summary_track.def_state = stunned(pd) ? STUN_WAIT_CLEAR : STUN_WAIT_START;
        return;
    }

    const RecompMeterPhase pa = p[summary_track.attacker];
    const RecompMeterPhase pd = p[1u - summary_track.attacker];
    /* The attacker's free frame is the first idle index after its run. A run
       that re-enters startup after active or recovery is a cancelled string:
       its total covers every move in it and it has no advantage. */
    if (!summary_track.attacker_done) {
        if (!summary_track.startup_done) {
            if (pa == RECOMP_METER_STARTUP) ++summary_track.startup;
            else summary_track.startup_done = true;
        }
        if (attacking(pa)) {
            if (pa == RECOMP_METER_STARTUP && summary_track.prev_a != RECOMP_METER_STARTUP)
                summary_track.cancelled = true;
            summary_track.prev_a = pa;
        } else {
            summary_track.attacker_done = true;
            summary_track.attacker_free_ok = pa == RECOMP_METER_IDLE;
            summary_track.free_a = f;
        }
    }

    /* A new defender stun must begin after start_a and by free_a; a stun
       already active at start_a or begun after free_a is another move's.
       A follow-up attack while the defender is still stunned invalidates
       the first move's advantage. */
    switch (summary_track.def_state) {
    case STUN_WAIT_CLEAR:
        if (!stunned(pd))
            summary_track.def_state = summary_track.attacker_done ? STUN_NONE : STUN_WAIT_START;
        else if (summary_track.attacker_done)
            summary_track.def_state = STUN_NONE;
        break;
    case STUN_WAIT_START:
        if (stunned(pd))
            summary_track.def_state = STUN_ACTIVE;
        else if (summary_track.attacker_done)
            summary_track.def_state = STUN_NONE;
        break;
    case STUN_ACTIVE:
        if (!stunned(pd)) {
            summary_track.free_d = f;
            summary_track.def_state = STUN_DONE;
        } else if (summary_track.attacker_done && attacking(pa)) {
            summary_track.def_state = STUN_NONE;
        }
        break;
    case STUN_DONE:
    case STUN_NONE:
        break;
    }
}

RecompMeterPhase recomp_frame_meter_move_phase(unsigned frame, unsigned startup, unsigned active,
    unsigned recovery)
{
    if (frame == 0u || frame > startup + active + recovery) return RECOMP_METER_IDLE;
    if (frame <= startup) return RECOMP_METER_STARTUP;
    return frame <= startup + active ? RECOMP_METER_ACTIVE : RECOMP_METER_RECOVERY;
}

void recomp_frame_meter_reset(void)
{
    length = free_run = 0u;
    frozen = false;
    memset(&summary_track, 0, sizeof summary_track);
}

void recomp_frame_meter_push(RecompMeterPhase p1, RecompMeterPhase p2)
{
    const bool idle = p1 == RECOMP_METER_IDLE && p2 == RECOMP_METER_IDLE;
    if (idle && (length == 0u || frozen)) return;
    if (!idle && frozen) recomp_frame_meter_reset();
    free_run = idle ? free_run + 1u : 0u;
    if (length == RECOMP_FRAME_METER_FRAMES) { /* a longer exchange scrolls: the bars show its latest frames */
        for (unsigned side = 0u; side < 2u; ++side)
            memmove(rows[side], rows[side] + 1, (RECOMP_FRAME_METER_FRAMES - 1u) * sizeof rows[side][0]);
        --length;
    }
    rows[0][length] = p1;
    rows[1][length] = p2;
    ++length;
    track_frame(p1, p2);
    if (free_run >= RECOMP_FRAME_METER_HOLD) frozen = true;
}

unsigned recomp_frame_meter_length(void) { return length; }
bool recomp_frame_meter_frozen(void) { return frozen; }

RecompMeterPhase recomp_frame_meter_phase(unsigned side, unsigned frame)
{
    return side < 2u && frame < length ? rows[side][frame] : RECOMP_METER_IDLE;
}

bool recomp_frame_meter_summary(RecompFrameMeterSummary *summary)
{
    if (summary == NULL) return false;
    memset(summary, 0, sizeof *summary);
    if (!summary_track.has_attacker) return false;
    summary->valid = true;
    summary->attacker = summary_track.attacker;
    summary->startup = summary_track.startup;
    if (!summary_track.attacker_done || !summary_track.attacker_free_ok) return true; /* running, or traded */
    summary->has_total = true;
    summary->total = summary_track.free_a - summary_track.start_a;
    if (summary_track.cancelled || summary_track.def_state != STUN_DONE) return true;
    summary->has_advantage = true;
    summary->advantage = (int)summary_track.free_d - (int)summary_track.free_a;
    return true;
}

void recomp_frame_meter_snapshot(RecompOverlayFrameMeter *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    if (length == 0u) return;
    out->visible = true;
    out->length = length > RECOMP_OVERLAY_METER_FRAMES ? RECOMP_OVERLAY_METER_FRAMES : length;
    for (unsigned side = 0u; side < 2u; ++side)
        for (unsigned i = 0u; i < out->length; ++i)
            out->phases[side][i] = (uint8_t)rows[side][i];
    RecompFrameMeterSummary s;
    if (recomp_frame_meter_summary(&s)) {
        out->summary_valid = true;
        out->attacker = s.attacker;
        out->startup = s.startup;
        out->has_total = s.has_total;
        out->total = s.total;
        out->has_advantage = s.has_advantage;
        out->advantage = s.advantage;
    }
}
