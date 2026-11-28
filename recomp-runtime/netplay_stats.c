/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "overlay.h"

#include <stdio.h>

#include <SDL3/SDL.h>

/* The readout sits in the bottom-right corner, where a fight draws nothing:
   the life bars, portraits, timer and round marks are along the top, the
   combo and damage text below them, and the stun meter inside the life bar.
   It stays clear of them at 4:3, 16:9 and the wider shapes, where the HUD is
   kept 16:9. A frame that waited for the other player is called a stall for a
   second, so one late pad stays readable. */
enum {
    STATS_SCALE_X100 = 200,  /* 2 px per dot, as the F3 meter */
    STATS_MARGIN = 12,       /* inside the game's own margins at every shape */
    STATS_ROW = 18,
    STALL_MS = 1000,
};

static bool enabled;

void recomp_netplay_stats_set_enabled(bool on) { enabled = on; }

unsigned recomp_netplay_stats_frame(RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms)
{
    if (!sample->active) {
        *meter = (RecompNetplayStatsMeter){0};
        return 0u;
    }
    if (meter->window_ms == 0.0) meter->window_ms = now_ms;
    if (sample->rewinds != meter->seen) {
        meter->seen = sample->rewinds;
        meter->last = sample->rewound;
        if (sample->rewound > meter->most) meter->most = sample->rewound;
    }
    if (sample->stalled) {
        meter->stall_ms = now_ms;
        meter->stall_seen = true;
    }
    if (now_ms - meter->window_ms >= 1000.0) {
        /* A new second: the deepest rollback of the last one is no longer counted. */
        meter->most = 0u;
        meter->window_ms = now_ms;
    }
    if (sample->ping_known && !sample->loopback)
        snprintf(meter->line[0], sizeof meter->line[0], "PING %3u MS", sample->ping_ms);
    else
        snprintf(meter->line[0], sizeof meter->line[0], "PING -- MS");
    snprintf(meter->line[1], sizeof meter->line[1], "DELAY %2u F", sample->input_delay);
    snprintf(meter->line[2], sizeof meter->line[2], "ROLLBACK %u/%u", meter->last, meter->most);
    const bool stalled = meter->stall_seen && now_ms - meter->stall_ms < (double)STALL_MS;
    snprintf(meter->line[3], sizeof meter->line[3], "%s",
        sample->dropped ? "NET DROP" : stalled ? "NET STALL" : sample->loopback ? "NET TEST" : "NET OK");
    meter->count = RECOMP_NETPLAY_STATS_LINES;
    return meter->count;
}

static uint32_t status_colour(const char *line)
{
    if (line[4] == 'D') return 0xffff7060u; /* DROP */
    if (line[4] == 'S') return 0xffffd24au; /* STALL */
    if (line[4] == 'T') return 0xffa8b8d8u; /* TEST */
    return 0xff88e088u;                     /* OK */
}

void recomp_netplay_stats_overlay(const RecompD3dPresenterTarget *target)
{
    static RecompNetplayStatsMeter meter;
    if (!enabled) return;
    /* Sample even without a session, so the next fight starts from a clean meter. */
    RecompNetplayStatsSample sample;
    const bool active = recomp_netplay_session_stats(&sample);
    const unsigned count = recomp_netplay_stats_frame(&meter, &sample, (double)SDL_GetTicksNS() / 1e6);
    if (!active || count == 0u) return;
    const float scale = (float)STATS_SCALE_X100 / 100.0f;
    float width = 0.0f;
    for (unsigned i = 0u; i < count; ++i) {
        const float line = recomp_overlay_text_width(meter.line[i], scale);
        if (line > width) width = line;
    }
    const float x = 640.0f - (float)STATS_MARGIN - width - 6.0f;
    const float height = (float)(count * STATS_ROW) + 6.0f;
    const float y = 480.0f - (float)STATS_MARGIN - height;
    recomp_overlay_rect(x, y, width + 12.0f, height, 0xb0000000u);
    for (unsigned i = 0u; i < count; ++i) {
        const uint32_t colour = i + 1u == count ? status_colour(meter.line[i]) : 0xffffffffu;
        recomp_overlay_text(x + 6.0f, y + 3.0f + (float)(i * STATS_ROW), scale, colour, meter.line[i]);
    }
    recomp_overlay_submit(target, recomp_overlay_display_aspect());
}
