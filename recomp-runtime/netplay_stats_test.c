/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "overlay.h"

#include <stdio.h>
#include <string.h>

/* netplay_stats.c's drawing hook links against these; the test drives the meter
   and counts what the hook draws. */
static unsigned rects, texts;
static float panel_x, panel_y, panel_w, panel_h, first_text_x, first_text_y;
static bool sample_valid;
static RecompNetplayStatsSample sample;
static void reset_draws(void) { rects = texts = 0u; }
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
    (void)scale; (void)argb; (void)text;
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
}
float recomp_overlay_display_aspect(void) { return 4.0f / 3.0f; }
bool recomp_netplay_session_stats(RecompNetplayStatsSample *out)
{
    *out = sample;
    return sample_valid && sample.active;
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
    expect("an empty meter draws nothing", rects == 0u && texts == 0u);

    s.active = true;
    s.loopback = true;
    s.input_delay = 0u;
    expect("a live session draws four lines", recomp_netplay_stats_frame(&meter, &s, 200.0) == 4u);
    const char *const test_lines[4] = {"PING -- MS", "DELAY  0 F", "ROLLBACK 0/0", "NET TEST"};
    lines_are(&meter, test_lines);

    /* A rewind: its frames are the "last", the deepest this second the "most". */
    s.rewinds = 1u;
    s.rewound = 3u;
    recomp_netplay_stats_frame(&meter, &s, 250.0);
    const char *const first_roll[4] = {"PING -- MS", "DELAY  0 F", "ROLLBACK 3/3", "NET TEST"};
    lines_are(&meter, first_roll);

    s.rewinds = 2u;
    s.rewound = 5u;
    recomp_netplay_stats_frame(&meter, &s, 300.0);
    const char *const deeper[4] = {"PING -- MS", "DELAY  0 F", "ROLLBACK 5/5", "NET TEST"};
    lines_are(&meter, deeper);

    /* A shallower rewind moves "last" but keeps the second's deepest. */
    s.rewinds = 3u;
    s.rewound = 2u;
    recomp_netplay_stats_frame(&meter, &s, 350.0);
    const char *const shallower[4] = {"PING -- MS", "DELAY  0 F", "ROLLBACK 2/5", "NET TEST"};
    lines_are(&meter, shallower);

    /* The same depth again is a new rewind, not a stale sample. */
    s.rewinds = 4u;
    recomp_netplay_stats_frame(&meter, &s, 400.0);
    expect("a repeated depth counts", meter.most == 5u);

    /* A second with no rewind: "most" is 0, the last rollback still stands. */
    recomp_netplay_stats_frame(&meter, &s, 1400.0);
    const char *const quiet[4] = {"PING -- MS", "DELAY  0 F", "ROLLBACK 2/0", "NET TEST"};
    lines_are(&meter, quiet);

    /* A live session: the measured round trip and the session's input delay. */
    s.loopback = false;
    s.ping_known = true;
    s.ping_ms = 37u;
    s.input_delay = 2u;
    s.rewinds = 5u;
    s.rewound = 4u;
    recomp_netplay_stats_frame(&meter, &s, 1450.0);
    const char *const live[4] = {"PING  37 MS", "DELAY  2 F", "ROLLBACK 4/4", "NET OK"};
    lines_are(&meter, live);

    /* One frame that waited for the other player keeps STALL up for a second. */
    s.stalled = true;
    recomp_netplay_stats_frame(&meter, &s, 1500.0);
    s.stalled = false;
    recomp_netplay_stats_frame(&meter, &s, 1600.0);
    expect("a stall stays readable", strcmp(meter.line[3], "NET STALL") == 0);
    recomp_netplay_stats_frame(&meter, &s, 2600.0);
    expect("and clears after a second", strcmp(meter.line[3], "NET OK") == 0);

    /* The other player going quiet is a drop, whatever the stall timer says. */
    s.stalled = true;
    s.dropped = true;
    recomp_netplay_stats_frame(&meter, &s, 2700.0);
    expect("a drop outranks a stall", strcmp(meter.line[3], "NET DROP") == 0);

    /* The PC SETTINGS row: off draws nothing even in a session. */
    recomp_netplay_stats_set_enabled(false);
    sample = s;
    sample_valid = true;
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("off draws nothing", rects == 0u && texts == 0u);
    recomp_netplay_stats_set_enabled(true);
    reset_draws();
    recomp_netplay_stats_overlay(NULL);
    expect("on draws the panel", rects == 1u && texts == RECOMP_NETPLAY_STATS_LINES);
    /* Bottom-right, clear of the fight HUD along the top (life bars, portraits,
       timer) and its combo and damage text below that. */
    expect("panel in the bottom-right corner", panel_x > 400.0f && panel_y > 300.0f &&
        panel_x + panel_w <= 640.0f && panel_y + panel_h <= 480.0f);
    expect("lines inside the panel", first_text_x >= panel_x && first_text_y >= panel_y &&
        first_text_y + 4.0f * 18.0f <= panel_y + panel_h);

    /* The end of a session clears the readout for the next one. */
    s.active = false;
    expect("hidden after the session", recomp_netplay_stats_frame(&meter, &s, 3000.0) == 0u);
    expect("meter cleared", meter.last == 0u && meter.most == 0u && meter.count == 0u);
    return failures == 0 ? 0 : 1;
}
