/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "overlay.h"

#include <stdio.h>

#include <SDL3/SDL.h>

/* The readout sits in the bottom-right corner, where a fight draws nothing:
   the life bars, portraits, timer and round marks are along the top, the
   combo and damage text below them, and the stun meter inside the life bar.
   It stays clear of them at 4:3, 16:9 and the wider shapes, where the HUD is
   kept 16:9. A rollback frame that waited a frame or more for the other player
   is called a stall for a second, so one late pad stays readable. */
enum {
    STATS_SCALE_X100 = 200,  /* 2 px per dot, as the F3 meter */
    STATS_MARGIN = 12,       /* inside the game's own margins at every shape */
    STATS_ROW = 18,
    STALL_MS = 1000,
};

static bool enabled;

void recomp_netplay_stats_set_enabled(bool on) { enabled = on; }

/* Follows the session in the meter's numbers; false when none runs, which clears it. */
static bool track(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *sample, double now_ms)
{
    const bool in_fallback = sample->fallback != RECOMP_NETPLAY_STATS_NONE;
    if (!sample->active && !in_fallback) {
        *meter = (RecompNetplayStatsMeter){0};
        return false;
    }
    if (sample->session != meter->session) {
        *meter = (RecompNetplayStatsMeter){0};
        meter->session = sample->session;
    }
    if (meter->window_ms == 0.0) meter->window_ms = now_ms;
    /* Roll the second over first, so a rewind on its first frame counts in the new one. */
    if (now_ms - meter->window_ms >= 1000.0) {
        meter->most = 0u;
        meter->window_ms = now_ms;
    }
    if (!in_fallback) {
        if (sample->rewinds != meter->seen) {
            meter->seen = sample->rewinds;
            meter->last = sample->rewound;
            if (sample->rewound > meter->most) meter->most = sample->rewound;
        }
        if (sample->window != 0u && sample->blocked_ms >= RECOMP_NETPLAY_STATS_STALL_MS) {
            meter->stall_ms = now_ms;
            meter->stall_seen = true;
        }
    }
    return true;
}

static void format_lines(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *sample, double now_ms)
{
    const bool in_fallback = sample->fallback != RECOMP_NETPLAY_STATS_NONE;
    if (!sample->ping_known || sample->loopback)
        snprintf(meter->line[0], sizeof meter->line[0], "PING -- MS");
    else if (sample->jitter_ms > 0u)
        snprintf(meter->line[0], sizeof meter->line[0], "PING %3u+-%u MS", sample->ping_ms, sample->jitter_ms);
    else
        snprintf(meter->line[0], sizeof meter->line[0], "PING %3u MS", sample->ping_ms);
    if (!in_fallback && sample->window != 0u)
        snprintf(meter->line[1], sizeof meter->line[1], "DELAY %u F WIN %u F", sample->delay, sample->window);
    else
        snprintf(meter->line[1], sizeof meter->line[1], "LOCKSTEP");
    if (in_fallback)
        snprintf(meter->line[2], sizeof meter->line[2], "ROLLBACK OFF");
    else
        snprintf(meter->line[2], sizeof meter->line[2], "ROLLBACK %u/%u", meter->last, meter->most);
    const bool stalled = meter->stall_seen && now_ms - meter->stall_ms < (double)STALL_MS;
    if (sample->loopback) {
        snprintf(meter->line[3], sizeof meter->line[3], "NET TEST");
        meter->status_colour = 0xffa8b8d8u;
    } else {
        const char *state = "OK";
        meter->status_colour = 0xff88e088u;
        if (sample->fallback == RECOMP_NETPLAY_STATS_DESYNC) {
            state = "DESYNC";
            meter->status_colour = 0xffff6868u;
        } else if (sample->fallback == RECOMP_NETPLAY_STATS_FALLBACK) {
            state = "FALLBACK";
            meter->status_colour = 0xffffd24au;
        } else if (stalled) {
            state = "STALL";
            meter->status_colour = 0xffffd24au;
        }
        snprintf(meter->line[3], sizeof meter->line[3], "NET %s %s", state, sample->relay ? "RELAY" : "P2P");
    }
    meter->count = RECOMP_NETPLAY_STATS_LINES;
}

unsigned recomp_netplay_stats_frame(RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms)
{
    if (!track(meter, sample, now_ms)) return 0u;
    format_lines(meter, sample, now_ms);
    return meter->count;
}

void recomp_netplay_stats_overlay(const RecompD3dPresenterTarget *target)
{
    static RecompNetplayStatsMeter meter;
    /* Sample with the readout off too: a session that ends clears the meter, and
       turning the row on mid-fight shows this session's numbers, not the last one's. */
    RecompNetplayStatsSample sample;
    (void)recomp_netplay_session_stats(&sample);
    const double now_ms = (double)SDL_GetTicksNS() / 1e6;
    /* The four lines are only worth formatting when they are drawn. */
    if (!track(&meter, &sample, now_ms) || !enabled) return;
    format_lines(&meter, &sample, now_ms);
    const unsigned count = meter.count;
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
        const uint32_t colour = i + 1u == count ? meter.status_colour : 0xffffffffu;
        recomp_overlay_text(x + 6.0f, y + 3.0f + (float)(i * STATS_ROW), scale, colour, meter.line[i]);
    }
    recomp_overlay_submit(target, recomp_overlay_display_aspect());
}
