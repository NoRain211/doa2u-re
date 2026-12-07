/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "overlay.h"

#include <stdio.h>
#include <string.h>

/* netplay_stats.c's drawing hook links against these; the test drives the meter
   and counts what the hook draws. */
static unsigned rects, texts, submits;
static char drawn[RECOMP_NETPLAY_STATS_LINES][RECOMP_NETPLAY_STATS_LINE_SIZE];
static uint32_t drawn_colour[RECOMP_NETPLAY_STATS_LINES];
static float panel_x, panel_y, panel_w, panel_h, first_text_x, first_text_y;
static bool sample_valid;
static RecompNetplayStatsSample sample;
static void reset_draws(void) { rects = texts = submits = 0u; }
void recomp_overlay_rect(float x, float y, float width, float height, uint32_t argb)
{
    (void)argb;
    if (rects == 0u) {
        panel_x = x; panel_y = y; panel_w = width; panel_h = height;
    }
    ++rects;
}
float recomp_overlay_text(float x, float y, float scale, uint32_t argb, const char *text)
{
    (void)scale;
    if (texts < RECOMP_NETPLAY_STATS_LINES) {
        snprintf(drawn[texts], sizeof drawn[texts], "%s", text);
        drawn_colour[texts] = argb;
    }
    if (texts == 0u) {
        first_text_x = x;
        first_text_y = y;
    }
    ++texts;
    return 0.0f;
}
float recomp_overlay_text_width(const char *text, float scale) { (void)text; (void)scale; return 40.0f; }
void recomp_overlay_submit(const RecompD3dPresenterTarget *target, float display_aspect)
{
    (void)target; (void)display_aspect;
    ++submits;
}
float recomp_overlay_display_aspect(void) { return 4.0f / 3.0f; }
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

static void lines_are(const RecompNetplayStatsMeter *meter, const char *const *want)
{
    for (unsigned i = 0u; i < RECOMP_NETPLAY_STATS_LINES; ++i)
        expect(want[i], meter->count == RECOMP_NETPLAY_STATS_LINES && strcmp(meter->line[i], want[i]) == 0);
}

int main(void)
{
    RecompNetplayStatsMeter meter = {0};
    RecompNetplayStatsSample s = {};

    /* No session: nothing to draw, and the next fight starts clean. */
    expect("hidden without a session", recomp_netplay_stats_frame(&meter, &s, 100.0) == 0u);
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("an empty meter draws nothing", rects == 0u && texts == 0u && submits == 0u);

    s.active = true;
    s.loopback = true;
    s.session = 1u;
    s.window = 6u;
    s.delay = 2u;
    expect("a live session draws four lines", recomp_netplay_stats_frame(&meter, &s, 200.0) == 4u);
    const char *const test_lines[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 0/0", "NET TEST"};
    lines_are(&meter, test_lines);

    /* A rewind: its frames are the "last", the deepest this second the "most". */
    s.rewinds = 1u;
    s.rewound = 3u;
    recomp_netplay_stats_frame(&meter, &s, 250.0);
    const char *const first_roll[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 3/3", "NET TEST"};
    lines_are(&meter, first_roll);

    s.rewinds = 2u;
    s.rewound = 5u;
    recomp_netplay_stats_frame(&meter, &s, 300.0);
    const char *const deeper[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 5/5", "NET TEST"};
    lines_are(&meter, deeper);

    /* A shallower rewind moves "last" but keeps the second's deepest. */
    s.rewinds = 3u;
    s.rewound = 2u;
    recomp_netplay_stats_frame(&meter, &s, 350.0);
    const char *const shallower[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 2/5", "NET TEST"};
    lines_are(&meter, shallower);

    /* A second with no rewind: "most" is 0, the last rollback still stands. */
    recomp_netplay_stats_frame(&meter, &s, 1400.0);
    const char *const quiet[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 2/0", "NET TEST"};
    lines_are(&meter, quiet);

    /* The same depth again is a new rewind, not a stale sample: only the counter says so. */
    s.rewinds = 4u;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    const char *const repeated[4] = {"PING -- MS", "DELAY 2 F WIN 6 F", "ROLLBACK 2/2", "NET TEST"};
    lines_are(&meter, repeated);
    {
        /* A rewind on the frame that starts the next second counts in that second. */
        RecompNetplayStatsMeter edge = meter;
        RecompNetplayStatsSample at_edge = s;
        at_edge.rewinds = 5u;
        at_edge.rewound = 3u;
        recomp_netplay_stats_frame(&edge, &at_edge, 2400.0);
        expect("a rewind on the second's first frame stays in its most", edge.most == 3u);
    }

    /* A live session: the measured pad round trip and the window in use. */
    s.loopback = false;
    s.ping_known = true;
    s.ping_ms = 37u;
    s.window = 4u;
    s.rewinds = 5u;
    s.rewound = 4u;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    const char *const live[4] = {"PING  37 MS", "DELAY 2 F WIN 4 F", "ROLLBACK 4/4", "NET OK P2P"};
    lines_are(&meter, live);

    /* The jitter shows beside the ping, the window beside the delay, and the route names the net line. */
    s.jitter_ms = 4u;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    expect("jitter beside the ping", strcmp(meter.line[0], "PING  37+-4 MS") == 0);
    s.jitter_ms = 0u;
    s.window = 8u;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    expect("delay beside the window", strcmp(meter.line[1], "DELAY 2 F WIN 8 F") == 0);
    s.window = 4u;
    s.relay = true;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    expect("relay names the route", strcmp(meter.line[3], "NET OK RELAY") == 0);
    s.relay = false;

    /* Jitter under a frame is not a stall; a wait of a frame or more keeps STALL up for a second. */
    s.blocked_ms = 1.0;
    recomp_netplay_stats_frame(&meter, &s, 1500.0);
    expect("a 1 ms wait is not a stall", strcmp(meter.line[3], "NET OK P2P") == 0);
    s.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    recomp_netplay_stats_frame(&meter, &s, 1550.0);
    expect("a frame's wait is a stall", strcmp(meter.line[3], "NET STALL P2P") == 0);
    s.blocked_ms = 0.0;
    recomp_netplay_stats_frame(&meter, &s, 1600.0);
    expect("a stall stays readable", strcmp(meter.line[3], "NET STALL P2P") == 0);
    recomp_netplay_stats_frame(&meter, &s, 2600.0);
    expect("and clears after a second", strcmp(meter.line[3], "NET OK P2P") == 0);

    /* Lockstep waits for the other's pad every frame by design: shown, never a stall. */
    s.window = 0u;
    s.blocked_ms = 60.0;
    recomp_netplay_stats_frame(&meter, &s, 2700.0);
    const char *const lockstep[4] = {"PING  37 MS", "LOCKSTEP", "ROLLBACK 4/0", "NET OK P2P"};
    lines_are(&meter, lockstep);
    s.window = 4u;
    s.blocked_ms = 0.0;

    /* A new session of the same boot starts clean, even with a rewind count that matches the old one. */
    s.session = 2u;
    s.rewinds = 5u;
    s.rewound = 0u;
    recomp_netplay_stats_frame(&meter, &s, 2800.0);
    expect("a new session clears the meter", meter.last == 0u && meter.most == 0u && meter.seen == 5u);

    /* Through the relay a stall says so; loopback is a test whatever the route. */
    s.relay = true;
    s.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    recomp_netplay_stats_frame(&meter, &s, 2900.0);
    expect("relay stall", strcmp(meter.line[3], "NET STALL RELAY") == 0);
    s.loopback = true;
    recomp_netplay_stats_frame(&meter, &s, 2950.0);
    expect("loopback is a test on the relay", strcmp(meter.line[3], "NET TEST") == 0);
    s.loopback = false;
    s.relay = false;
    s.blocked_ms = 0.0;

    /* The PC SETTINGS row: off draws nothing even in a session. */
    recomp_netplay_stats_set_enabled(false);
    sample = s;
    sample_valid = true;
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("off draws nothing", rects == 0u && texts == 0u && submits == 0u);
    recomp_netplay_stats_set_enabled(true);
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("on draws the panel", rects == 1u && texts == RECOMP_NETPLAY_STATS_LINES);
    expect("on sends the panel to the presenter once", submits == 1u);
    /* Bottom-right, clear of the fight HUD along the top (life bars, portraits,
       timer) and its combo and damage text below that. */
    expect("panel in the bottom-right corner", panel_x > 400.0f && panel_y > 300.0f &&
        panel_x + panel_w <= 640.0f && panel_y + panel_h <= 480.0f);
    expect("lines inside the panel", first_text_x >= panel_x && first_text_y >= panel_y &&
        first_text_y + 4.0f * 18.0f <= panel_y + panel_h);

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
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("a restarted session shows its own numbers", texts == RECOMP_NETPLAY_STATS_LINES &&
        strcmp(drawn[2], "ROLLBACK 0/0") == 0);
    /* Turned on mid-session, it shows what the session already did. */
    recomp_netplay_stats_set_enabled(false);
    sample.rewinds = 1u;
    sample.rewound = 4u;
    recomp_netplay_stats_overlay(NULL);
    recomp_netplay_stats_set_enabled(true);
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("turning it on shows the session so far", strcmp(drawn[2], "ROLLBACK 4/4") == 0);

    /* A stall seen while the row is off shows the moment it is turned on, with the current ping. */
    recomp_netplay_stats_set_enabled(false);
    sample.window = 4u;
    sample.blocked_ms = RECOMP_NETPLAY_STATS_STALL_MS;
    sample.ping_known = true;
    sample.ping_ms = 55u;
    recomp_netplay_stats_overlay(NULL);
    sample.blocked_ms = 0.0;
    sample.ping_ms = 61u;
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("off formats and draws nothing", rects == 0u && texts == 0u && submits == 0u);
    recomp_netplay_stats_set_enabled(true);
    recomp_netplay_stats_overlay(NULL);
    expect("on shows a stall seen while off", strcmp(drawn[3], "NET STALL P2P") == 0 &&
        strcmp(drawn[0], "PING  61 MS") == 0);

    /* Lockstep fallback after desync or other mid-fight handback keeps the readout visible. */
    s.active = false;
    s.fallback = RECOMP_NETPLAY_STATS_DESYNC;
    s.ping_known = true;
    s.ping_ms = 42u;
    s.jitter_ms = 3u;
    s.window = 0u;
    s.relay = false;
    expect("desync fallback draws four lines", recomp_netplay_stats_frame(&meter, &s, 2960.0) == 4u);
    const char *const desync_p2p[4] = {"PING  42+-3 MS", "LOCKSTEP", "ROLLBACK OFF", "NET DESYNC P2P"};
    lines_are(&meter, desync_p2p);
    s.relay = true;
    recomp_netplay_stats_frame(&meter, &s, 2970.0);
    expect("desync fallback on relay names the route", strcmp(meter.line[3], "NET DESYNC RELAY") == 0);
    s.fallback = RECOMP_NETPLAY_STATS_FALLBACK;
    recomp_netplay_stats_frame(&meter, &s, 2980.0);
    const char *const fallback_relay[4] = {"PING  42+-3 MS", "LOCKSTEP", "ROLLBACK OFF", "NET FALLBACK RELAY"};
    lines_are(&meter, fallback_relay);
    s.relay = false;
    recomp_netplay_stats_frame(&meter, &s, 2990.0);
    expect("non-desync fallback on P2P", strcmp(meter.line[3], "NET FALLBACK P2P") == 0);

    /* Overlay draws red for DESYNC and amber for FALLBACK while active is false. */
    sample = s;
    sample.fallback = RECOMP_NETPLAY_STATS_DESYNC;
    sample_valid = true;
    recomp_netplay_stats_set_enabled(true);
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("desync fallback draws in red", rects == 1u && texts == RECOMP_NETPLAY_STATS_LINES &&
        strcmp(drawn[2], "ROLLBACK OFF") == 0 && strcmp(drawn[3], "NET DESYNC P2P") == 0 &&
        drawn_colour[3] == 0xffff6868u);
    sample.fallback = RECOMP_NETPLAY_STATS_FALLBACK;
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("non-desync fallback draws in amber", rects == 1u && texts == RECOMP_NETPLAY_STATS_LINES &&
        strcmp(drawn[3], "NET FALLBACK P2P") == 0 && drawn_colour[3] == 0xffffd24au);

    /* The end of a session clears the readout for the next one. */
    s.active = false;
    s.fallback = RECOMP_NETPLAY_STATS_NONE;
    expect("hidden after the session", recomp_netplay_stats_frame(&meter, &s, 3000.0) == 0u);
    expect("meter cleared", meter.last == 0u && meter.most == 0u && meter.count == 0u);
    return failures == 0 ? 0 : 1;
}
