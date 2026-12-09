/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "overlay_hud.h"

#include <stdio.h>

/* netplay_stats.c's overlay hook samples this stub and publishes structured
   telemetry snapshots via overlay_hud.c. */
static bool sample_valid;
static RecompNetplayStatsSample sample;
bool recomp_netplay_session_stats(RecompNetplayStatsSample *out)
{
    *out = sample;
    return sample_valid && (sample.active || sample.fallback != RECOMP_NETPLAY_STATS_NONE);
}

static int failures;

static void expect(const char *what, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL netplay stats: %s\n", what);
        ++failures;
    }
}

static RecompOverlayNetplayStats take_netplay(void)
{
    RecompOverlayHudSnapshot hud;
    recomp_overlay_hud_take_all(&hud);
    return hud.netplay;
}

/* One shown frame: track the meter, then read the snapshot the HUD would draw. */
static RecompOverlayNetplayStats shown(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *s, double now_ms)
{
    RecompOverlayNetplayStats snap;
    recomp_netplay_stats_track(meter, s, now_ms);
    recomp_netplay_stats_snapshot(meter, s, now_ms, &snap);
    return snap;
}

static void expect_rollback(const char *what, const RecompOverlayNetplayStats *snap, uint32_t last, uint32_t most)
{
    expect(what, snap->rollback_last == last && snap->rollback_max_1s == most);
}

int main(void)
{
    RecompNetplayStatsMeter meter = {0};
    RecompNetplayStatsSample s = {};

    /* No session: nothing to draw, and the next fight starts clean. */
    RecompOverlayNetplayStats snap = shown(&meter, &s, 100.0);
    expect("hidden without a session", !snap.visible);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("an empty meter publishes hidden snapshot", !snap.visible);

    s.active = true;
    s.loopback = true;
    s.session = 1u;
    s.window = 6u;
    s.delay = 2u;
    snap = shown(&meter, &s, 200.0);
    expect("a live session shows the readout", snap.visible);
    expect("a loopback session is a test with no ping", snap.loopback && !snap.ping_known);
    expect("the delay and window are the session's", snap.delay == 2u && snap.window == 6u);
    expect("loopback is not a stall or a relay", !snap.stalled && !snap.relay);
    expect_rollback("no rollback yet", &snap, 0u, 0u);

    /* A rewind: its frames are the "last", the deepest this second the "most". */
    s.rewinds = 1u;
    s.rewound = 3u;
    snap = shown(&meter, &s, 250.0);
    expect_rollback("first rewind is 3/3", &snap, 3u, 3u);

    s.rewinds = 2u;
    s.rewound = 5u;
    snap = shown(&meter, &s, 300.0);
    expect_rollback("a deeper rewind is 5/5", &snap, 5u, 5u);

    /* A shallower rewind moves "last" but keeps the second's deepest. */
    s.rewinds = 3u;
    s.rewound = 2u;
    snap = shown(&meter, &s, 350.0);
    expect_rollback("a shallower rewind is 2/5", &snap, 2u, 5u);

    /* A second with no rewind: "most" is 0, the last rollback still stands. */
    snap = shown(&meter, &s, 1400.0);
    expect_rollback("a quiet second is 2/0", &snap, 2u, 0u);

    /* The same depth again is a new rewind, not a stale sample: only the counter says so. */
    s.rewinds = 4u;
    snap = shown(&meter, &s, 1450.0);
    expect_rollback("a repeated depth is a new rewind 2/2", &snap, 2u, 2u);
    {
        /* A rewind on the frame that starts the next second counts in that second. */
        RecompNetplayStatsMeter edge = meter;
        RecompNetplayStatsSample at_edge = s;
        at_edge.rewinds = 5u;
        at_edge.rewound = 3u;
        recomp_netplay_stats_track(&edge, &at_edge, 2400.0);
        expect("a rewind on the second's first frame stays in its most", edge.most == 3u);
    }

    /* A live session: the measured pad round trip and the window in use. */
    s.loopback = false;
    s.ping_known = true;
    s.ping_ms = 37u;
    s.window = 4u;
    s.rewinds = 5u;
    s.rewound = 4u;
    snap = shown(&meter, &s, 1450.0);
    expect("a live session shows its pad round trip", snap.visible && snap.ping_known && snap.ping_ms == 37u &&
        snap.jitter_ms == 0u && !snap.loopback);
    expect("the window and delay in use are shown", snap.window == 4u && snap.delay == 2u);
    expect("the route is P2P and the wait is clear", !snap.relay && !snap.stalled && snap.fallback == 0u);
    expect_rollback("live rollback is 4/4", &snap, 4u, 4u);

    /* The jitter shows beside the ping, the window beside the delay, and the route names the net line. */
    s.jitter_ms = 4u;
    snap = shown(&meter, &s, 1450.0);
    expect("jitter beside the ping", snap.ping_ms == 37u && snap.jitter_ms == 4u);
    s.jitter_ms = 0u;
    s.window = 8u;
    snap = shown(&meter, &s, 1450.0);
    expect("delay beside the window", snap.delay == 2u && snap.window == 8u);
    s.window = 4u;
    s.relay = true;
    snap = shown(&meter, &s, 1450.0);
    expect("relay names the route", snap.relay && !snap.stalled);
    s.relay = false;

    /* Jitter under a frame is not a stall; a wait of a frame or more keeps STALL up for a second. */
    s.blocked_ms = 1.0;
    snap = shown(&meter, &s, 1500.0);
    expect("a 1 ms wait is not a stall", !snap.stalled);
    s.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    snap = shown(&meter, &s, 1550.0);
    expect("a frame's wait is a stall", snap.stalled && !snap.relay);
    s.blocked_ms = 0.0;
    snap = shown(&meter, &s, 1600.0);
    expect("a stall stays readable", snap.stalled);
    snap = shown(&meter, &s, 2600.0);
    expect("and clears after a second", !snap.stalled);

    /* Lockstep waits for the other's pad every frame by design: shown, never a stall. */
    s.window = 0u;
    s.blocked_ms = 60.0;
    snap = shown(&meter, &s, 2700.0);
    expect("lockstep shows no window, the ping and the rollback", snap.visible && snap.window == 0u &&
        snap.ping_known && snap.ping_ms == 37u);
    expect("lockstep is never a stall", !snap.stalled);
    expect_rollback("lockstep keeps the last rollback, with no deepest", &snap, 4u, 0u);
    s.window = 4u;
    s.blocked_ms = 0.0;

    /* A new session of the same boot starts clean, even with a rewind count that matches the old one. */
    s.session = 2u;
    s.rewinds = 5u;
    s.rewound = 0u;
    shown(&meter, &s, 2800.0);
    expect("a new session clears the meter", meter.last == 0u && meter.most == 0u && meter.seen == 5u);

    /* Through the relay a stall says so; loopback is a test whatever the route. */
    s.relay = true;
    s.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    snap = shown(&meter, &s, 2900.0);
    expect("relay stall", snap.stalled && snap.relay);
    s.loopback = true;
    snap = shown(&meter, &s, 2950.0);
    expect("loopback is a test on the relay", snap.loopback && !snap.stalled);
    s.loopback = false;
    s.relay = false;
    s.blocked_ms = 0.0;

    /* Structured snapshot: 48-bucket wrap order (oldest -> newest), per-bucket
       rollback reset, multi-bucket stall fill, and true sliding 1-second max. */
    {
        RecompNetplayStatsMeter ring = {0};
        RecompNetplayStatsSample rs = {0};
        rs.active = true;
        rs.session = 99u;
        rs.window = 6u;
        rs.delay = 2u;
        rs.ping_known = true;
        double t = 1000.0;
        for (unsigned i = 0u; i < 60u; ++i) {
            rs.ping_ms = 20u + i;
            if (i == 55u) { rs.rewinds = 1u; rs.rewound = 4u; }
            recomp_netplay_stats_track(&ring, &rs, t);
            t += 125.0;
        }
        RecompOverlayNetplayStats rsnap;
        recomp_netplay_stats_snapshot(&ring, &rs, t, &rsnap);
        expect("history caps at 48 buckets", rsnap.history_count == RECOMP_OVERLAY_NETPLAY_HISTORY);
        expect("history preserves oldest-to-newest chronological order after wrap",
            rsnap.history[0].ping_ms < rsnap.history[RECOMP_OVERLAY_NETPLAY_HISTORY - 1u].ping_ms);
        expect("sliding 1s max still sees rollback 5 buckets ago (625 ms)", rsnap.rollback_max_1s == 4u);
        expect("subsequent quiet buckets reset per-bucket rollback to 0",
            rsnap.history[RECOMP_OVERLAY_NETPLAY_HISTORY - 1u].rollback == 0u);
        /* Multi-bucket stall: a 625 ms gap since the last bucket fills 5 consecutive stalled bars. */
        rs.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
        recomp_netplay_stats_track(&ring, &rs, t + 500.0);
        recomp_netplay_stats_snapshot(&ring, &rs, t + 500.0, &rsnap);
        unsigned stalled_bars = 0u;
        for (unsigned i = 0u; i < RECOMP_OVERLAY_NETPLAY_HISTORY; ++i)
            if (rsnap.history[i].stalled != 0u) ++stalled_bars;
        expect("multi-bucket stall carries stalled marker across skipped buckets", stalled_bars == 5u &&
            rsnap.history[RECOMP_OVERLAY_NETPLAY_HISTORY - 5u].stalled != 0u);
        expect("a stall that closes buckets does not mark the new open bucket", ring.bucket_stalled == 0u);
        expect("history points record ping validity",
            rsnap.history[RECOMP_OVERLAY_NETPLAY_HISTORY - 1u].ping_known != 0u);

        /* A recovered stall does not paint a later idle gap as stalled. */
        RecompNetplayStatsMeter gap = {0};
        RecompNetplayStatsSample gs = rs;
        gs.session = 100u;
        gs.blocked_ms = 0.0;
        gs.ping_known = false;
        recomp_netplay_stats_track(&gap, &gs, 1000.0);
        gs.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
        recomp_netplay_stats_track(&gap, &gs, 1050.0);
        gs.blocked_ms = 0.0;
        recomp_netplay_stats_track(&gap, &gs, 1625.0);
        recomp_netplay_stats_snapshot(&gap, &gs, 1625.0, &rsnap);
        stalled_bars = 0u;
        for (unsigned i = 0u; i < rsnap.history_count; ++i)
            if (rsnap.history[i].stalled != 0u) ++stalled_bars;
        expect("only the bucket that stalled is marked", rsnap.history_count == 6u && stalled_bars == 1u &&
            rsnap.history[1].stalled != 0u);
        expect("points before a ping is measured are unknown", rsnap.history[0].ping_known == 0u);
    }

    /* The PC SETTINGS row: off publishes nothing even in a session. */
    recomp_netplay_stats_set_enabled(false);
    sample = s;
    sample_valid = true;
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("off hides snapshot", !snap.visible);
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("on publishes visible snapshot", snap.visible && snap.ping_known && snap.ping_ms == 37u &&
        snap.delay == 2u && snap.window == 4u && !snap.relay && !snap.loopback);

    /* The meter keeps sampling while the row is off, so an old session's numbers never
       show: session 1 rewinds deep with the row off and ends, session 2 turns it on. */
    recomp_netplay_stats_set_enabled(false);
    sample = s;
    sample.session = 7u;
    sample.rewinds = 3u;
    sample.rewound = 9u;
    recomp_netplay_stats_overlay(NULL);
    sample.active = false;
    recomp_netplay_stats_overlay(NULL);
    sample.active = true;
    sample.session = 8u;
    sample.rewinds = 0u;
    sample.rewound = 0u;
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("a restarted session shows its own numbers", snap.visible &&
        snap.rollback_last == 0u && snap.rollback_max_1s == 0u);
    /* Turned on mid-session, it shows what the session already did. */
    recomp_netplay_stats_set_enabled(false);
    sample.rewinds = 1u;
    sample.rewound = 4u;
    recomp_netplay_stats_overlay(NULL);
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("turning it on shows the session so far", snap.visible &&
        snap.rollback_last == 4u && snap.rollback_max_1s == 4u);

    /* A stall seen while the row is off shows the moment it is turned on, with the current ping. */
    recomp_netplay_stats_set_enabled(false);
    sample.window = 4u;
    sample.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    sample.ping_known = true;
    sample.ping_ms = 55u;
    recomp_netplay_stats_overlay(NULL);
    sample.blocked_ms = 0.0;
    sample.ping_ms = 61u;
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("off hides snapshot while still tracking", !snap.visible);
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("on shows a stall seen while off", snap.visible && snap.stalled && snap.ping_ms == 61u);

    /* Toggling off clears the published snapshot immediately. */
    recomp_netplay_stats_set_enabled(false);
    snap = take_netplay();
    expect("disabling clears published snapshot immediately", !snap.visible);

    /* Lockstep fallback after desync or other mid-fight handback keeps the readout visible. */
    s.active = false;
    s.fallback = RECOMP_NETPLAY_STATS_DESYNC;
    s.ping_known = true;
    s.ping_ms = 42u;
    s.jitter_ms = 3u;
    s.window = 0u;
    s.relay = false;
    snap = shown(&meter, &s, 2960.0);
    expect("desync fallback shows the readout on P2P", snap.visible && snap.fallback == RECOMP_NETPLAY_STATS_DESYNC &&
        !snap.relay && snap.ping_ms == 42u && snap.jitter_ms == 3u && snap.window == 0u);
    s.relay = true;
    snap = shown(&meter, &s, 2970.0);
    expect("desync fallback on relay names the route", snap.relay && snap.fallback == RECOMP_NETPLAY_STATS_DESYNC);
    s.fallback = RECOMP_NETPLAY_STATS_FALLBACK;
    snap = shown(&meter, &s, 2980.0);
    expect("fallback on relay names the route", snap.relay && snap.fallback == RECOMP_NETPLAY_STATS_FALLBACK);
    s.relay = false;
    snap = shown(&meter, &s, 2990.0);
    expect("non-desync fallback on P2P", !snap.relay && snap.fallback == RECOMP_NETPLAY_STATS_FALLBACK);

    /* Overlay publishes DESYNC and FALLBACK snapshots while active is false. */
    sample = s;
    sample.fallback = RECOMP_NETPLAY_STATS_DESYNC;
    sample_valid = true;
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("desync fallback publishes visible snapshot", snap.visible &&
        snap.fallback == RECOMP_NETPLAY_STATS_DESYNC && snap.window == 0u);
    sample.fallback = RECOMP_NETPLAY_STATS_FALLBACK;
    recomp_netplay_stats_overlay(NULL);
    snap = take_netplay();
    expect("non-desync fallback publishes visible snapshot", snap.visible &&
        snap.fallback == RECOMP_NETPLAY_STATS_FALLBACK && snap.window == 0u);

    /* The end of a session clears the readout for the next one. */
    s.active = false;
    s.fallback = RECOMP_NETPLAY_STATS_NONE;
    snap = shown(&meter, &s, 3000.0);
    expect("hidden after the session", !snap.visible);
    expect("meter cleared", meter.last == 0u && meter.most == 0u);
    return failures == 0 ? 0 : 1;
}
