/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_NETPLAY_STATS_H
#define DOA2U_RECOMP_NETPLAY_STATS_H

#include "d3d_presenter.h"
#include "overlay_hud.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A corner readout of a rollback fight, from the session the runtime keeps
   (docs/rollback-netcode.md): the pad ping, the rollback window, the frames
   the last rewind ran again and the most any rewind did in the last second,
   and whether the fight waited on the other player, with a rolling ping,
   rollback and stall graph. It reads the session and publishes a snapshot to
   the presenter's ImGui HUD (overlay_hud.h): no guest memory, no input and no
   network traffic. PC SETTINGS' Netplay Stats row turns it on. */

/* Why a Live fight left rollback and returned to the game's own lockstep while
   both players remained in the match (netplay_session.cpp). */
typedef enum RecompNetplayStatsFallback {
    RECOMP_NETPLAY_STATS_NONE = 0,
    RECOMP_NETPLAY_STATS_FALLBACK = 1, /* rewind, save or peer-ended handback */
    RECOMP_NETPLAY_STATS_DESYNC = 2,   /* desync check mismatch */
} RecompNetplayStatsFallback;

/* One shown frame of a session, as netplay_session.cpp reports it. */
typedef struct RecompNetplayStatsSample {
    bool active;         /* a rollback session runs */
    bool loopback;       /* RECOMP_ROLLBACK=loopback: a generated peer, so no round trip */
    bool ping_known;     /* the transport has measured a pad round trip */
    uint32_t ping_ms;    /* from stamping a pad to its ack: the network plus up to one of the
                            other side's frames, and the last value while a wait goes on */
    uint32_t session;    /* counts this boot's sessions, so a new one starts a clean meter */
    uint32_t window;     /* frames this side may run ahead of the other's pads; 0 is lockstep */
    uint32_t rewinds;    /* rewinds this session has taken */
    uint32_t rewound;    /* frames the most recent rewind ran again; stays until the next */
    double blocked_ms;   /* how long the newest frame lacked the other player's pads */
    uint32_t jitter_ms;  /* smoothed pad round-trip jitter in ms; 0 when unknown or steady */
    uint32_t delay;      /* active local input delay in frames */
    bool relay;          /* routed through the matchmaker relay, not direct P2P */
    RecompNetplayStatsFallback fallback; /* non-zero while lockstep carries the fight after handback */
} RecompNetplayStatsSample;

/* A wait of this long in a rollback window means the other player is more
   than the window behind: a hitch, where a shorter one is jitter. A lockstep
   frame waits for the other's pad by design, so it never counts. */
#define RECOMP_NETPLAY_STATS_STALL_MS 17.0

enum { RECOMP_NETPLAY_STATS_LINES = 4, RECOMP_NETPLAY_STATS_LINE_SIZE = 40 };

typedef struct RecompNetplayStatsMeter {
    uint32_t last;       /* the last rollback's frames */
    uint32_t most;       /* the deepest rollback this second */
    uint32_t seen;       /* the session's rewind count the last sample reported */
    uint32_t session;    /* the session the numbers belong to */
    double stall_ms;     /* when a frame last waited for the other player */
    bool stall_seen;
    double history_ms;       /* start of the current telemetry bucket */
    uint8_t bucket_rollback; /* deepest rollback seen in the current bucket */
    uint8_t bucket_stalled;  /* non-zero if a stall occurred in the current bucket */
    uint8_t history_count;   /* samples stored in history[] (0..48) */
    uint8_t history_head;    /* next write slot in history[] */
    RecompOverlayNetplayPoint history[RECOMP_OVERLAY_NETPLAY_HISTORY];
    char line[RECOMP_NETPLAY_STATS_LINES][RECOMP_NETPLAY_STATS_LINE_SIZE];
    uint32_t status_colour; /* ARGB for the final status line */
    unsigned count;         /* lines to draw; 0 hides the readout */
} RecompNetplayStatsMeter;

/* Fills the meter's lines for one shown frame at now_ms, a monotonic clock
   above 0, and returns how many there are; 0 when no session runs, which also
   clears the meter, as does a sample from a different session than the last.
   "Last" is the newest rewind's frames, kept while it stands; "most" is the
   deepest this second, 0 after a second with none. Call it every shown frame
   whether the readout is on or not, so turning it on shows current numbers. */
unsigned recomp_netplay_stats_frame(RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms);
/* Fills a presenter HUD snapshot from the tracked meter and latest sample
   (for rendering and unit tests). */
void recomp_netplay_stats_snapshot(const RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms, RecompOverlayNetplayStats *out);
/* PC SETTINGS' Netplay Stats row: Off (the default) publishes nothing. */
void recomp_netplay_stats_set_enabled(bool on);
/* The runner's overlay hook: samples the session once per shown frame and
   publishes the snapshot the HUD draws (or clears it when off or idle). */
void recomp_netplay_stats_overlay(const RecompD3dPresenterTarget *target);

/* The session's numbers for the meter (netplay_session.cpp). */
bool recomp_netplay_session_stats(RecompNetplayStatsSample *sample);

#ifdef __cplusplus
}
#endif

#endif
