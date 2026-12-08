/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_stats.h"
#include "host_time.h"
#include "overlay_hud.h"

#include <stdio.h>
#include <string.h>

/* The readout sits in the bottom-right corner of the active game picture,
   where a fight draws nothing: life bars, portraits, timer and round marks
   are along the top, combo/damage below them, and the stun meter inside the
   life bar. When the DOA6 Frame Data bar is also visible, the presenter lifts
   the card cleanly above it (or places it beside it on ultrawide). A rollback
   frame that waited a frame or more for the other player is called a stall for
   a second, so one late pad stays readable. */
enum {
    STALL_MS = 1000,
    HISTORY_BUCKET_MS = 125,   /* 8 buckets/sec -> 6 seconds of rolling history */
    SLIDING_1S_COMMITTED = 7,  /* 7 committed buckets (875 ms) + open bucket (0..125 ms) = 1 s */
};

static bool enabled;

void recomp_netplay_stats_set_enabled(bool on)
{
    enabled = on;
    if (!on) recomp_overlay_hud_publish_netplay(NULL);
}

static void push_history(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *sample,
    uint8_t rollback, uint8_t stalled)
{
    const bool known = sample->ping_known && !sample->loopback;
    const uint32_t ping = known ? sample->ping_ms : 0u;
    RecompOverlayNetplayPoint pt;
    pt.ping_ms = ping > 999u ? 999u : (uint16_t)ping;
    pt.rollback = rollback;
    pt.stalled = stalled;
    pt.ping_known = known ? 1u : 0u;
    meter->history[meter->history_head] = pt;
    meter->history_head = (uint8_t)((meter->history_head + 1u) % RECOMP_OVERLAY_NETPLAY_HISTORY);
    if (meter->history_count < RECOMP_OVERLAY_NETPLAY_HISTORY) ++meter->history_count;
}

static uint32_t sliding_1s_max(const RecompNetplayStatsMeter *meter)
{
    uint32_t best = meter->bucket_rollback;
    const unsigned n = meter->history_count < SLIDING_1S_COMMITTED
        ? meter->history_count : SLIDING_1S_COMMITTED;
    for (unsigned i = 0u; i < n; ++i) {
        const unsigned idx = (meter->history_head + RECOMP_OVERLAY_NETPLAY_HISTORY - 1u - i) %
            RECOMP_OVERLAY_NETPLAY_HISTORY;
        if (meter->history[idx].rollback > best) best = meter->history[idx].rollback;
    }
    return best;
}

/* Follows the session in the meter's numbers; false when none runs, which clears it. */
static bool track(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *sample, double now_ms)
{
    if (!sample->active) {
        *meter = (RecompNetplayStatsMeter){0};
        return false;
    }
    if (sample->session != meter->session) {
        *meter = (RecompNetplayStatsMeter){0};
        meter->session = sample->session;
    }
    const bool frame_stalled = sample->window != 0u && sample->blocked_ms >= RECOMP_NETPLAY_STATS_STALL_MS;
    /* A stall that closes buckets is drawn in them, not again in the new open bucket. */
    bool closed = false;
    if (meter->history_ms == 0.0) {
        meter->history_ms = now_ms;
        push_history(meter, sample, 0u, frame_stalled ? 1u : 0u);
        closed = true;
    } else if (now_ms > meter->history_ms) {
        const double elapsed = now_ms - meter->history_ms;
        if (elapsed >= (double)HISTORY_BUCKET_MS) {
            unsigned steps = (unsigned)(elapsed / (double)HISTORY_BUCKET_MS);
            if (steps >= RECOMP_OVERLAY_NETPLAY_HISTORY) {
                steps = RECOMP_OVERLAY_NETPLAY_HISTORY;
                meter->history_ms = now_ms;
            } else {
                meter->history_ms += (double)steps * (double)HISTORY_BUCKET_MS;
            }
            /* The closing bucket keeps its own stall; skipped buckets are stalled only
               when this frame's wait spans them. */
            push_history(meter, sample, meter->bucket_rollback,
                (meter->bucket_stalled != 0u || frame_stalled) ? 1u : 0u);
            for (unsigned i = 1u; i < steps; ++i)
                push_history(meter, sample, 0u, frame_stalled ? 1u : 0u);
            meter->bucket_rollback = 0u;
            meter->bucket_stalled = 0u;
            closed = true;
        }
    }
    if (sample->rewinds != meter->seen) {
        meter->seen = sample->rewinds;
        meter->last = sample->rewound;
        const uint8_t clamped = sample->rewound > 255u ? 255u : (uint8_t)sample->rewound;
        if (clamped > meter->bucket_rollback) meter->bucket_rollback = clamped;
    }
    if (frame_stalled) {
        meter->stall_ms = now_ms;
        meter->stall_seen = true;
        if (!closed) meter->bucket_stalled = 1u;
    }
    meter->most = sliding_1s_max(meter);
    return true;
}

static void format_lines(RecompNetplayStatsMeter *meter, const RecompNetplayStatsSample *sample, double now_ms)
{
    if (!sample->ping_known || sample->loopback)
        snprintf(meter->line[0], sizeof meter->line[0], "PING -- MS");
    else if (sample->jitter_ms > 0u)
        snprintf(meter->line[0], sizeof meter->line[0], "PING %3u+-%u MS", sample->ping_ms, sample->jitter_ms);
    else
        snprintf(meter->line[0], sizeof meter->line[0], "PING %3u MS", sample->ping_ms);
    if (sample->window != 0u)
        snprintf(meter->line[1], sizeof meter->line[1], "DELAY %u F WIN %u F", sample->delay, sample->window);
    else
        snprintf(meter->line[1], sizeof meter->line[1], "LOCKSTEP");
    snprintf(meter->line[2], sizeof meter->line[2], "ROLLBACK %u/%u", meter->last, meter->most);
    const bool stalled = meter->stall_seen && now_ms - meter->stall_ms < (double)STALL_MS;
    if (sample->loopback)
        snprintf(meter->line[3], sizeof meter->line[3], "NET TEST");
    else if (stalled)
        snprintf(meter->line[3], sizeof meter->line[3], "%s", sample->relay ? "NET STALL RELAY" : "NET STALL P2P");
    else
        snprintf(meter->line[3], sizeof meter->line[3], "%s", sample->relay ? "NET OK RELAY" : "NET OK P2P");
    meter->count = RECOMP_NETPLAY_STATS_LINES;
}

unsigned recomp_netplay_stats_frame(RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms)
{
    if (!track(meter, sample, now_ms)) return 0u;
    format_lines(meter, sample, now_ms);
    return meter->count;
}

void recomp_netplay_stats_snapshot(const RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms, RecompOverlayNetplayStats *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    if (meter == NULL || sample == NULL || !sample->active) return;
    out->visible = true;
    out->loopback = sample->loopback;
    out->ping_known = sample->ping_known && !sample->loopback;
    out->relay = sample->relay;
    out->stalled = !sample->loopback && meter->stall_seen && now_ms - meter->stall_ms < (double)STALL_MS;
    out->ping_ms = out->ping_known ? sample->ping_ms : 0u;
    out->jitter_ms = out->ping_known ? sample->jitter_ms : 0u;
    out->delay = sample->delay;
    out->window = sample->window;
    out->rollback_last = meter->last;
    out->rollback_max_1s = meter->most;
    const unsigned count = meter->history_count > RECOMP_OVERLAY_NETPLAY_HISTORY
        ? RECOMP_OVERLAY_NETPLAY_HISTORY : meter->history_count;
    out->history_count = (uint8_t)count;
    const unsigned start = (meter->history_head + RECOMP_OVERLAY_NETPLAY_HISTORY - count) %
        RECOMP_OVERLAY_NETPLAY_HISTORY;
    for (unsigned i = 0u; i < count; ++i)
        out->history[i] = meter->history[(start + i) % RECOMP_OVERLAY_NETPLAY_HISTORY];
}

void recomp_netplay_stats_overlay(const RecompD3dPresenterTarget *target)
{
    static RecompNetplayStatsMeter meter;
    (void)target;
    /* Sample with the readout off too: a session that ends clears the meter, and
       turning the row on mid-fight shows this session's numbers, not the last one's. */
    RecompNetplayStatsSample sample;
    (void)recomp_netplay_session_stats(&sample);
    const double now_ms = recomp_host_monotonic_ms();
    if (!track(&meter, &sample, now_ms) || !enabled) {
        recomp_overlay_hud_publish_netplay(NULL);
        return;
    }
    RecompOverlayNetplayStats snapshot;
    recomp_netplay_stats_snapshot(&meter, &sample, now_ms, &snapshot);
    recomp_overlay_hud_publish_netplay(&snapshot);
}
