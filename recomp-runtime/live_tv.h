/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TV_H
#define DOA2U_RECOMP_LIVE_TV_H

/* DOA TV: MK8 TV-style slotless public lobby spectating, channel surfing,
   on-demand msg10 fan-out publishing, waitlist slot holds, and two-way
   spectator <-> player transitions. */
#include "input_model.h"
#include "live_backend.h"
#include "overlay_text.h"
#include "runtime.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum RecompLiveTvMode {
    RECOMP_LIVE_TV_IDLE = 0,
    RECOMP_LIVE_TV_BROWSER,    /* DOA TV match boxes screen open */
    RECOMP_LIVE_TV_WATCHING,   /* slotless spectating via shadow host */
    RECOMP_LIVE_TV_JOINING,    /* leaving shadow host to take a real player slot */
    RECOMP_LIVE_TV_STEPPING,   /* leaving real non-host slot to enter slotless spectating */
} RecompLiveTvMode;

/* Read-only snapshot for the DOA TV overlay renderer. */
typedef struct RecompLiveTvUiSnapshot {
    RecompLiveTvMode mode;
    const RecompLiveTvRow *rows;
    uint32_t row_count;
    int selected_row;
    bool list_loading;
    bool in_fight;
    bool open_now;
    bool join_after_match;
    bool overlay_hidden;
    uint8_t watch_viewers;
    uint8_t watch_max;
    uint8_t waitlist_pos;
    uint8_t offer_seconds;
    char host_name[32];
    char fighter0[32];
    char fighter1[32];
    char notice[96];
    bool show_notice;
} RecompLiveTvUiSnapshot;

void recomp_live_tv_ui_snapshot(RecompLiveTvUiSnapshot *out);
void recomp_live_tv_set_native_ui(bool enabled);

/* Lifecycle:
   - recomp_live_tv_reset: host-only reset (never runs guest code; safe during
     runtime teardown when guest memory may already be freed).
   - recomp_live_tv_on_logoff: live logoff while guest is running; tears down
     any active shadow session before resetting host state. */
void recomp_live_tv_reset(void);
void recomp_live_tv_on_logoff(void);
void recomp_live_tv_attach_backend(const RecompLiveBackend *backend);

/* True while slotless spectating is active (shadow host owns guest datagrams). */
bool recomp_live_tv_spectating(void);
RecompLiveTvMode recomp_live_tv_mode(void);
/* Live viewer count of the lobby this runner is currently playing in (or watching). */
uint8_t recomp_live_tv_viewer_count(void);
/* True when this runner is a fighter in a real lobby and should upload msg10 to the matchmaker. */
bool recomp_live_tv_should_publish(void);

/* Once per frame (called from recomp_live_pump / frame tick): polls pending
   TV requests, pushes host lobby state, advances waitlist countdowns, handles
   step-back-after-match, and publishes the RECOMP_OVERLAY_SPECTATOR panel. */
void recomp_live_tv_tick(uint64_t now_ms);

/* Host pad filter (called from runner.cpp after quit prompt / before guest):
   handles DOA TV browser navigation, channel-surfing, waitlist accept/decline,
   overlay hide toggle, and native menu RB/Black entry shortcuts. Passing
   gamepad == NULL resets the edge detector on pad disconnect.
   Returns true if the input was consumed by the DOA TV overlay. */
bool recomp_live_tv_filter_pad(uint32_t port, RecompInputGamepad *gamepad, uint64_t now_ms);

/* Publisher hooks called from live_fight.c (during real Live matches):
   - record_ready: called right after online_msg10_load_ring_record fills a
     complete msg10 state record; uploads header (once) and frame when watched.
   - stream_ended: called when the fight's msg10 stream ends (subtype 10). */
void recomp_live_tv_on_msg10_record(const uint8_t *record, uint32_t record_size);
void recomp_live_tv_on_msg10_end(void);

/* Manual lookup for DOA ONLINE menu/spectator hooks owned by DOA TV. */
RecompFunction recomp_live_tv_lookup(uint32_t guest_address);

/* Programmatic entry points (also used by tests and menu hooks): */
void recomp_live_tv_open_browser(void);
void recomp_live_tv_close_browser(void);
bool recomp_live_tv_watch_kid(const uint8_t kid[8]);
void recomp_live_tv_leave(void);
bool recomp_live_tv_request_join(void);
bool recomp_live_tv_request_step_back(void);
void recomp_live_tv_channel_step(int delta);
void recomp_live_tv_toggle_overlay(void);

/* Pure shadow-host helpers exposed for deterministic unit tests. */
size_t recomp_live_tv_build_type2(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user);
size_t recomp_live_tv_build_type10(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user);
size_t recomp_live_tv_build_msg08_role(uint8_t *out, size_t capacity, uint8_t subtype,
    uint64_t host_xuid, uint32_t match_role, uint32_t seq);
size_t recomp_live_tv_wrap_msg10(uint8_t *out, size_t capacity, const uint8_t *record,
    uint32_t record_size, uint64_t sender_xuid, bool force_first_flag);

/* Testable overlay builder (fills text without publishing globally). */
void recomp_live_tv_format_overlay(RecompOverlayText *text);

#ifdef __cplusplus
}
#endif

#endif
