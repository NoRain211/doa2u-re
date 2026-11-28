/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_NETPLAY_STATS_H
#define DOA2U_RECOMP_NETPLAY_STATS_H

#include "d3d_presenter.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A corner readout of a rollback fight, from the session the runtime keeps
   (docs/rollback-netcode.md): the round-trip ping, the session's input delay,
   the frames the last rewind ran again and the most any rewind did in the last
   second, and whether the fight is waiting on the other player. It reads the
   session and draws host text only: no guest memory, no input and no network
   traffic. PC SETTINGS' Netplay Stats row turns it on. */

/* One shown frame of a session, as netplay_session.cpp reports it. */
typedef struct RecompNetplayStatsSample {
    bool active;         /* a rollback session runs */
    bool loopback;       /* RECOMP_ROLLBACK=loopback: a generated peer, so no round trip */
    bool ping_known;     /* the transport has measured a round trip */
    uint32_t ping_ms;
    uint32_t input_delay; /* frames both sides hold their pads back */
    uint32_t rewinds;    /* rewinds this session has taken */
    uint32_t rewound;    /* frames the most recent rewind ran again; stays until the next */
    bool stalled;        /* this frame waited for the other player's pads */
    bool dropped;        /* the other player went quiet or left */
} RecompNetplayStatsSample;

enum { RECOMP_NETPLAY_STATS_LINES = 4, RECOMP_NETPLAY_STATS_LINE_SIZE = 40 };

typedef struct RecompNetplayStatsMeter {
    uint32_t last;       /* the last rollback's frames */
    uint32_t most;       /* the deepest rollback this second */
    uint32_t seen;       /* the session's rewind count the last sample reported */
    double window_ms;    /* the current second's start */
    double stall_ms;     /* when a frame last waited for the other player */
    bool stall_seen;
    char line[RECOMP_NETPLAY_STATS_LINES][RECOMP_NETPLAY_STATS_LINE_SIZE];
    unsigned count;      /* lines to draw; 0 hides the readout */
} RecompNetplayStatsMeter;

/* Fills the meter's lines for one shown frame at now_ms, a monotonic clock
   above 0, and returns how many there are; 0 when no session runs, which also
   clears the meter for the next fight. "Last" is the newest rewind's frames,
   kept while it stands; "most" is the deepest this second, 0 after a second
   with none. */
unsigned recomp_netplay_stats_frame(RecompNetplayStatsMeter *meter,
    const RecompNetplayStatsSample *sample, double now_ms);
/* PC SETTINGS' Netplay Stats row: Off (the default) draws nothing. */
void recomp_netplay_stats_set_enabled(bool on);
/* The runner's overlay hook: samples the session and draws the readout in the
   top-right corner once per shown frame. */
void recomp_netplay_stats_overlay(const RecompD3dPresenterTarget *target);

/* The session's numbers for the meter (netplay_session.cpp). */
bool recomp_netplay_session_stats(RecompNetplayStatsSample *sample);

#ifdef __cplusplus
}
#endif

#endif
