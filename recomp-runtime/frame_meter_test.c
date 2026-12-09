/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_meter.h"
#include "runner_assets.h"
#include "texture_upscale.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The frame meter's phases, exchange summary, freeze, reset and presenter
   snapshot. */

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static void push_n(unsigned n, RecompMeterPhase a, RecompMeterPhase b)
{
    for (unsigned i = 0u; i < n; ++i) recomp_frame_meter_push(a, b);
}

/* P1: startup 4, active 2, recovery 7 (13 frames). P2 stands for the startup,
   then is hit for 14 frames from the first active frame. P2 is free 5 frames
   after P1 (the hit on frame 5 lasts until frame 18, P1 free on frame 14). */
static void exchange(void)
{
    for (unsigned f = 1u; f <= 13u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 4u, 2u, 7u);
        recomp_frame_meter_push(p1, f >= 5u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
}

int main(void)
{
    expect("phase 0 idle", recomp_frame_meter_move_phase(0u, 4u, 2u, 7u) == RECOMP_METER_IDLE);
    expect("phase startup", recomp_frame_meter_move_phase(4u, 4u, 2u, 7u) == RECOMP_METER_STARTUP);
    expect("phase active", recomp_frame_meter_move_phase(5u, 4u, 2u, 7u) == RECOMP_METER_ACTIVE &&
        recomp_frame_meter_move_phase(6u, 4u, 2u, 7u) == RECOMP_METER_ACTIVE);
    expect("phase recovery", recomp_frame_meter_move_phase(7u, 4u, 2u, 7u) == RECOMP_METER_RECOVERY &&
        recomp_frame_meter_move_phase(13u, 4u, 2u, 7u) == RECOMP_METER_RECOVERY);
    expect("phase past the end", recomp_frame_meter_move_phase(14u, 4u, 2u, 7u) == RECOMP_METER_IDLE);

    recomp_frame_meter_reset();
    RecompFrameMeterSummary s;
    expect("null arguments", !recomp_frame_meter_summary(NULL));
    expect("no exchange", !recomp_frame_meter_summary(&s));
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("idle frames before an action are not recorded", recomp_frame_meter_length() == 0u);

    exchange();
    expect("recorded", recomp_frame_meter_length() == 18u && !recomp_frame_meter_frozen());
    expect("p1 row", recomp_frame_meter_phase(0u, 0u) == RECOMP_METER_STARTUP &&
        recomp_frame_meter_phase(0u, 4u) == RECOMP_METER_ACTIVE &&
        recomp_frame_meter_phase(0u, 12u) == RECOMP_METER_RECOVERY &&
        recomp_frame_meter_phase(0u, 13u) == RECOMP_METER_IDLE);
    expect("p2 row", recomp_frame_meter_phase(1u, 3u) == RECOMP_METER_IDLE &&
        recomp_frame_meter_phase(1u, 4u) == RECOMP_METER_HIT_STUN);
    expect("summary while p2 is stunned",
        recomp_frame_meter_summary(&s) && s.valid && s.attacker == 0u && s.startup == 4u && s.has_total &&
        s.total == 13u && !s.has_advantage);

    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("full summary", recomp_frame_meter_summary(&s) && s.has_advantage && s.advantage == 5);

    /* Both free for a few frames: it freezes and takes no more frames. */
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    const unsigned frozen_length = recomp_frame_meter_length();
    expect("frozen", recomp_frame_meter_frozen());
    push_n(30u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("freeze holds", recomp_frame_meter_length() == frozen_length && recomp_frame_meter_summary(&s) &&
        s.advantage == 5);

    /* Snapshot exports the recorded bars and exchange summary for the presenter HUD. */
    RecompOverlayFrameMeter snap;
    recomp_frame_meter_snapshot(&snap);
    expect("snapshot exports bars and summary",
        snap.visible && snap.length == frozen_length &&
        snap.phases[0][0] == RECOMP_METER_STARTUP &&
        snap.phases[0][4] == RECOMP_METER_ACTIVE &&
        snap.phases[0][12] == RECOMP_METER_RECOVERY &&
        snap.phases[1][4] == RECOMP_METER_HIT_STUN &&
        snap.summary_valid && snap.attacker == 0u && snap.startup == 4u &&
        snap.has_total && snap.total == 13u && snap.has_advantage && snap.advantage == 5);
    recomp_frame_meter_reset();
    recomp_frame_meter_snapshot(&snap);
    expect("empty meter snapshot is hidden", !snap.visible && snap.length == 0u);
    exchange();
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);

    /* A new action clears it and starts again; a P2 move that leaves P1 stunned favours P2. */
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_STARTUP);
    expect("reset on a new action", !recomp_frame_meter_frozen() && recomp_frame_meter_length() == 1u &&
        recomp_frame_meter_phase(1u, 0u) == RECOMP_METER_STARTUP);
    recomp_frame_meter_snapshot(&snap);
    expect("snapshot tracks updated exchange", snap.visible && snap.length == 1u &&
        snap.phases[1][0] == RECOMP_METER_STARTUP);
    recomp_frame_meter_push(RECOMP_METER_GUARD_STUN, RECOMP_METER_ACTIVE);
    recomp_frame_meter_push(RECOMP_METER_GUARD_STUN, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("p2 attacker, p1 free first", recomp_frame_meter_summary(&s) && s.attacker == 1u &&
        s.startup == 1u && s.total == 2u && s.has_advantage && s.advantage == 1);

    /* A whiff has no advantage; a long exchange keeps its first frames. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 20u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 3u, 1u, 12u), RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff", recomp_frame_meter_summary(&s) && s.has_total && s.total == 16u && !s.has_advantage);
    /* An exchange longer than the bars: the snapshot caps the bars at 80 but
       still reports the whole exchange's summary. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 100u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 3u, 1u, 90u),
            f >= 4u && f <= 96u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    recomp_frame_meter_snapshot(&snap);
    expect("long exchange snapshot caps bars and keeps the full summary",
        recomp_frame_meter_summary(&s) && s.has_total && s.total > RECOMP_OVERLAY_METER_FRAMES && s.has_advantage &&
        snap.visible && snap.length == RECOMP_OVERLAY_METER_FRAMES && snap.summary_valid &&
        snap.has_total && snap.total == s.total && snap.has_advantage && snap.advantage == s.advantage);
    /* A whiff, then a punish inside the hold: the defender's own move is no advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 2u, 1u, 3u), RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_STARTUP);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_RECOVERY);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff then punish", recomp_frame_meter_summary(&s) && s.attacker == 0u && s.has_total &&
        s.total == 6u && !s.has_advantage);

    /* A whiff, a short idle, then a second move that hits: the whiff has no advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 2u, 1u, 3u), RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(4u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff then a hit", recomp_frame_meter_summary(&s) && s.has_total && s.total == 6u && !s.has_advantage);

    /* The defender leaves guard stun straight into its own move, with no idle frame. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 13u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 4u, 2u, 7u),
            f <= 4u ? RECOMP_METER_IDLE : f <= 9u ? RECOMP_METER_GUARD_STUN : RECOMP_METER_STARTUP);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_ACTIVE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("punish with no idle frame", recomp_frame_meter_summary(&s) && s.total == 13u && s.has_advantage &&
        s.advantage == -4);

    /* A cancelled string: startup, active, recovery, startup again with no idle frame. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_RECOVERY, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("cancelled string", recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 10u &&
        !s.has_advantage);

    /* The attacker was in guard stun before its startup. */
    recomp_frame_meter_reset();
    push_n(3u, RECOMP_METER_GUARD_STUN, RECOMP_METER_IDLE);
    push_n(4u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_GUARD_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("stunned before startup", recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total &&
        s.total == 6u && s.total >= s.startup && s.has_advantage && s.advantage == 2);

    /* A trade: the attacker is hit during its move. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_STARTUP);
    push_n(3u, RECOMP_METER_HIT_STUN, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("trade", recomp_frame_meter_summary(&s) && s.startup == 2u && !s.has_total && !s.has_advantage);

    /* Both free on the same frame prints 0F with no sign. */
    recomp_frame_meter_reset();
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_GUARD_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("zero advantage", recomp_frame_meter_summary(&s) && s.has_advantage && s.advantage == 0);

    /* An already-active defender stun is not this move's contact, even if P1
       whiffs while P2 is still stunned. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(4u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("pre-existing defender stun is not a contact", recomp_frame_meter_summary(&s) &&
        s.startup == 3u && s.has_total && s.total == 8u && !s.has_advantage);

    /* A pre-existing defender stun that ends before a new hit still reports
       the new hit's advantage. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_KNOCKDOWN);
    push_n(1u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("new stun after pre-existing stun reports advantage", recomp_frame_meter_summary(&s) &&
        s.startup == 3u && s.has_total && s.total == 6u && s.has_advantage && s.advantage == 3);

    /* Exchanges longer than 80 frames keep the first 80 blocks but still report
       Total and Advantage once the exchange ends. */
    recomp_frame_meter_reset();
    push_n(10u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(78u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("long exchange past 80 frames keeps total and advantage",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_summary(&s) && s.startup == 10u && s.has_total && s.total == 90u &&
        s.has_advantage && s.advantage == 5);

    recomp_frame_meter_reset();
    push_n(4u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_KNOCKDOWN);
    push_n(14u, RECOMP_METER_RECOVERY, RECOMP_METER_KNOCKDOWN);
    push_n(70u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("defender stun past 80 frames keeps advantage",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total && s.total == 20u &&
        s.has_advantage && s.advantage == 70);

    /* A combo link: move 1 finishes while P2 is still stunned, then P1 starts
       a follow-up attack that keeps P2 stunned across the rest of the combo.
       Move 1 keeps its startup and total, with no bogus advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 39u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 14u, 2u, 23u);
        recomp_frame_meter_push(p1, f >= 15u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(8u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(14u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(180u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    {
        RecompOverlayFrameMeter meter;
        recomp_frame_meter_snapshot(&meter);
        expect("combo link suppresses advantage",
            recomp_frame_meter_summary(&s) && s.attacker == 0u && s.startup == 14u && s.has_total &&
            s.total == 39u && !s.has_advantage && meter.summary_valid && meter.attacker == 0u &&
            meter.startup == 14u && meter.has_total && meter.total == 39u && !meter.has_advantage);
    }

    /* A follow-up started on the exact frame P2 leaves stun still keeps move 1's advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 2u, 1u, 3u);
        recomp_frame_meter_push(p1, f >= 3u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("follow-up on defender recovery frame keeps advantage",
        recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 6u &&
        s.has_advantage && s.advantage == 1);

    /* A blockstring link started while P2 is still in guard stun suppresses advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 2u, 1u, 3u);
        recomp_frame_meter_push(p1, f >= 3u ? RECOMP_METER_GUARD_STUN : RECOMP_METER_IDLE);
    }
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    push_n(3u, RECOMP_METER_STARTUP, RECOMP_METER_GUARD_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_GUARD_STUN);
    push_n(4u, RECOMP_METER_RECOVERY, RECOMP_METER_GUARD_STUN);
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("blockstring link suppresses advantage",
        recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 6u && !s.has_advantage);

    /* A single move transitioning from hit stun directly into knockdown still reports advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 10u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 4u, 2u, 4u);
        recomp_frame_meter_push(p1, f >= 5u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(4u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(16u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("single move hit stun into knockdown keeps advantage",
        recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total && s.total == 10u &&
        s.has_advantage && s.advantage == 20);

    recomp_frame_meter_reset();
    push_n(RECOMP_FRAME_METER_FRAMES + 20u, RECOMP_METER_RECOVERY, RECOMP_METER_IDLE);
    expect("capped", recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES);

    /* A long stun combo: the bars scroll to the latest 80 frames, and once the
       first move has scrolled off, the next move to start is summarized. */
    recomp_frame_meter_reset();
    push_n(10u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(88u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN); /* 100 frames: the first move is off the bars */
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    expect("combo scroll: the first move is summarized until a new one starts",
        recomp_frame_meter_summary(&s) && s.startup == 10u && s.total == 100u);
    push_n(6u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(5u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    expect("combo scroll: bars keep the latest 80 frames",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 1u) == RECOMP_METER_IDLE &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 2u) == RECOMP_METER_RECOVERY &&
        recomp_frame_meter_phase(0u, RECOMP_FRAME_METER_FRAMES - 10u) == RECOMP_METER_STARTUP &&
        recomp_frame_meter_phase(1u, 0u) == RECOMP_METER_HIT_STUN);
    recomp_frame_meter_snapshot(&snap);
    expect("combo scroll: the summary follows the latest move",
        recomp_frame_meter_summary(&s) && s.attacker == 0u && s.startup == 6u && s.has_total && s.total == 13u &&
        !s.has_advantage && snap.length == RECOMP_FRAME_METER_FRAMES && snap.startup == 6u && snap.total == 13u &&
        snap.phases[0][RECOMP_FRAME_METER_FRAMES - 10u] == RECOMP_METER_STARTUP);
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("combo scroll: still freezes and resets", recomp_frame_meter_frozen());
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    expect("combo scroll: a new exchange starts clean", recomp_frame_meter_length() == 1u);

    if (failures != 0) return EXIT_FAILURE;
    puts("frame meter ok");
    return EXIT_SUCCESS;
}
