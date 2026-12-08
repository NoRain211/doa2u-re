/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_OVERLAY_HUD_H
#define DOA2U_RECOMP_OVERLAY_HUD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Structured HUD snapshots rendered by the presenter's Dear ImGui overlay
   (overlay_imgui_panel.cpp), independent of guest RAM writes and 100%
   rollback-safe. Both Frame Data and Netplay Stats may be visible
   simultaneously; the game thread publishes each snapshot and the presenter
   thread reads a copy. */

enum {
    RECOMP_OVERLAY_METER_FRAMES = 80,
    RECOMP_OVERLAY_NETPLAY_HISTORY = 48,
    /* A frame-data or netplay snapshot not refreshed within this window (e.g.
       if a scene stops flushing 2D or the game stops presenting) expires. */
    RECOMP_OVERLAY_HUD_STALE_MS = 250,
};

typedef enum RecompOverlayFighterStatus {
    RECOMP_FIGHTER_STATUS_STANDING = 0,
    RECOMP_FIGHTER_STATUS_CROUCHING = 1,
    RECOMP_FIGHTER_STATUS_AIRBORNE = 2,
    RECOMP_FIGHTER_STATUS_DOWNED = 3,
    RECOMP_FIGHTER_STATUS_GUARDING = 4,
    RECOMP_FIGHTER_STATUS_HIT_STUN = 5,
    RECOMP_FIGHTER_STATUS_CRITICAL_STUN = 6,
    RECOMP_FIGHTER_STATUS_THROWN = 7,
    RECOMP_FIGHTER_STATUS_HELD = 8,
    RECOMP_FIGHTER_STATUS_THROW = 9,
    RECOMP_FIGHTER_STATUS_HOLD = 10,
} RecompOverlayFighterStatus;

typedef enum RecompOverlayMoveCategory {
    RECOMP_MOVE_CAT_HIGH_P = 0,
    RECOMP_MOVE_CAT_HIGH_K = 1,
    RECOMP_MOVE_CAT_MID_P = 2,
    RECOMP_MOVE_CAT_MID_K = 3,
    RECOMP_MOVE_CAT_LOW_P = 4,
    RECOMP_MOVE_CAT_LOW_K = 5,
    RECOMP_MOVE_CAT_HIGH = 6,   /* High hold (no punch/kick split) */
    RECOMP_MOVE_CAT_LOW = 7,    /* Low hold (no punch/kick split) */
    RECOMP_MOVE_CAT_NONE = 0xff,
} RecompOverlayMoveCategory;

typedef enum RecompOverlayMoveKind {
    RECOMP_MOVE_KIND_NONE = 0,
    RECOMP_MOVE_KIND_STRIKE = 1,
    RECOMP_MOVE_KIND_THROW = 2,
    RECOMP_MOVE_KIND_HOLD = 3,
    RECOMP_MOVE_KIND_DOWN_ATTACK = 4,
} RecompOverlayMoveKind;

typedef enum RecompOverlayMoveTracking {
    RECOMP_MOVE_TRACKING_NONE = 0,
    RECOMP_MOVE_TRACKING_NO = 1,
    RECOMP_MOVE_TRACKING_YES = 2,
} RecompOverlayMoveTracking;

typedef enum RecompOverlayFrameDataPage {
    RECOMP_FRAME_DATA_PAGE_LEFT = 0,
    RECOMP_FRAME_DATA_PAGE_RIGHT = 1,
    RECOMP_FRAME_DATA_PAGE_BOTH = 2,
    RECOMP_FRAME_DATA_PAGES = 3,
} RecompOverlayFrameDataPage;

typedef struct RecompOverlayFighterInfo {
    bool valid;
    uint16_t startup;
    uint16_t active;
    uint16_t recovery;
    uint8_t outcome;        /* matches RecompFrameDataMove::outcome (0..4) */
    int16_t advantage;
    uint8_t counter;        /* 0 normal, 1 CH, 2 HCH */
    uint16_t damage;        /* last/base move damage */
    uint16_t damage_pct;    /* damage scaling / revision percentage; 0 if unset */
    uint16_t combo_damage;  /* current combo damage dealt by this side */
    uint16_t max_combo;     /* highest combo damage this round */
    uint16_t crit_damage;   /* opponent's critical stun damage taken */
    uint16_t crit_limit;    /* opponent's critical stun damage allowance */
    uint8_t status;         /* RecompOverlayFighterStatus */
    uint8_t facing;         /* 0 forward, 1 back turned */
    uint8_t move_category;  /* RecompOverlayMoveCategory */
    uint8_t move_kind;      /* RecompOverlayMoveKind */
    uint8_t tracking;       /* RecompOverlayMoveTracking */
} RecompOverlayFighterInfo;

typedef struct RecompOverlayFrameMeter {
    bool visible;
    unsigned length;
    uint8_t phases[2][RECOMP_OVERLAY_METER_FRAMES];
    bool summary_valid;
    unsigned attacker;
    unsigned startup;
    bool has_total;
    unsigned total;
    bool has_advantage;
    int advantage;
} RecompOverlayFrameMeter;

typedef struct RecompOverlayFrameData {
    bool visible;
    bool online;
    uint8_t page;           /* RecompOverlayFrameDataPage */
    bool locked;            /* FIX/RELEASE DISPLAY freeze toggle */
    RecompOverlayFighterInfo side[2];
    RecompOverlayFrameMeter meter;
} RecompOverlayFrameData;

typedef struct RecompOverlayNetplayPoint {
    uint16_t ping_ms;
    uint8_t rollback;       /* deepest rollback recorded in this bucket */
    uint8_t stalled;        /* non-zero if a stall occurred in this bucket */
    uint8_t ping_known;     /* ping_ms was measured; unknown points are not plotted */
} RecompOverlayNetplayPoint;

typedef struct RecompOverlayNetplayStats {
    bool visible;
    bool loopback;
    bool ping_known;
    bool relay;
    bool stalled;
    uint8_t fallback;       /* RecompNetplayStatsFallback: 0 none, 1 desync, 2 fallback */
    uint32_t ping_ms;
    uint32_t jitter_ms;
    uint32_t delay;
    uint32_t window;        /* 0 = lockstep */
    uint32_t rollback_last;
    uint32_t rollback_max_1s;
    uint8_t history_count;
    RecompOverlayNetplayPoint history[RECOMP_OVERLAY_NETPLAY_HISTORY];
} RecompOverlayNetplayStats;

typedef struct RecompOverlayHudSnapshot {
    RecompOverlayFrameData frame_data;
    RecompOverlayNetplayStats netplay;
} RecompOverlayHudSnapshot;

void recomp_overlay_hud_publish_frame_data(const RecompOverlayFrameData *data);
/* Explicit-clock variant for deterministic staleness tests. */
void recomp_overlay_hud_publish_frame_data_at(const RecompOverlayFrameData *data, double now_ms);

void recomp_overlay_hud_publish_netplay(const RecompOverlayNetplayStats *stats);
void recomp_overlay_hud_publish_netplay_at(const RecompOverlayNetplayStats *stats, double now_ms);

/* Atomically copies both active, unhidden HUD snapshots under a single lock.
   Returns true when at least one HUD panel is visible. */
bool recomp_overlay_hud_take_all(RecompOverlayHudSnapshot *out);
bool recomp_overlay_hud_take_all_at(RecompOverlayHudSnapshot *out, double now_ms);

/* Photo mode / free-camera hide toggle (scene_freeze_adapter.c). */
void recomp_overlay_hud_set_hidden(bool hidden);
bool recomp_overlay_hud_hidden(void);

/* True when a fresh, unhidden Frame Data HUD snapshot is active (used by
   hold_feedback.c to clear the bottom Skill Info bar). */
bool recomp_overlay_hud_frame_data_visible(void);
bool recomp_overlay_hud_any_visible(void);

#ifdef __cplusplus
}
#endif

#endif
