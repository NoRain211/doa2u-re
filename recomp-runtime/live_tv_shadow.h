/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TV_SHADOW_H
#define DOA2U_RECOMP_LIVE_TV_SHADOW_H

/* DOA TV shadow-host protocol & /DOA2.xbe guest memory seam: builds retail
   session datagrams (types 2, 8, 10, 14, 16) that satisfy DOA2U's validators
   and reads/writes the verified Live lobby globals for publishing and joins. */
#include "live_backend.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified /DOA2.xbe guest addresses (see docs/xbox-live.md and game_state.c). */
enum {
    TV_ONLINE_SESSION_KEY = 0x00f21cdcu,  /* g_online_session_key (8-byte XNKID) */
    TV_SESSION_PLAYERS = 0x00f096f8u,     /* g_session_players: 8 x 0x5e slots */
    TV_SESSION_PLAYER_BYTES = 0x5eu,
    TV_SESSION_PLAYER_COUNT = 0x00f099ecu,
    TV_SESSION_RECORDS = 0x00f192a8u,     /* g_session_player_record_ptrs: 8 x u32, parallel to the slots */
    TV_MATCH_ROLE = 0x00f09a44u,
    TV_LOCKSTEP_FLAGS = 0x00f0a548u,
    TV_LOCKSTEP_P0 = 0x00f1a190u,
    TV_LOCKSTEP_P1 = 0x00f1a198u,
    TV_LOCAL_XUID = 0x00f191f4u,
    TV_SETTINGS_RECORD = 0x00f19a2cu,     /* g_online_session_settings (0x31-byte type-14 body) */
    TV_SETTINGS_BYTES = 0x31u,
    TV_TAG_MODE = TV_SETTINGS_RECORD + 0x24u, /* g_online_tag_mode (u8 inside settings) */
    TV_MATCH_SEQ = TV_SETTINGS_RECORD + 0x2bu,/* g_online_match_seq (u32 inside settings) */
    TV_HEADER_SINGLE_A = 0x00f09668u,     /* g_online_msg10_single_hdr_a (u32) */
    TV_HEADER_SINGLE_B = 0x00f0966cu,     /* g_online_msg10_single_hdr_b (u8) */
    TV_HEADER_TAG_A = 0x00f1abf8u,        /* g_online_msg10_tag_hdr_a (u32) */
    TV_HEADER_TAG_B = 0x00f1abfcu,        /* g_online_msg10_tag_hdr_b (u32) */
    TV_HEADER_TAG_C = 0x00f1ac00u,        /* g_online_msg10_tag_hdr_c (u8) */
    TV_SEARCH_RECORDS = 0x00f1d2f0u,      /* 25 x 0x2f4 search records */
    TV_SEARCH_RECORD_BYTES = 0x2f4u,
    TV_SEARCH_COUNT = 0x00f24910u,
    TV_ONLINE_STATE = 0x00f24904u,        /* g_online_state (6 idle, 0xa in session, 0xe joining) */
    TV_LIVE_PAGES = 0x00f25208u,          /* g_live_pages (+0x84 next, +0x88 mode, +0x870 lobby substate) */
    TV_LIVE_PAGE_TABLE = 0x007c0040u,     /* stride 20; +0x0c begin_leave */
    TV_RECENT_PLAYERS = 0x00f1b080u,      /* g_recent_players: 30 x 0x40, +0 XUID, +0x38 profile record pointer */
    TV_RECENT_PLAYER_BYTES = 0x40u,
    TV_RECENT_PLAYER_MAX = 30u,
    TV_RECENT_PLAYER_COUNT = 0x00f1caa8u,
    TV_PROFILE_RECORD_GRADE = 0x25u,      /* u8 in a profile record: the grade a lobby row shows */
    TV_ONLINE_SESSION_JOIN = 0x002a4300u, /* online_session_join(index, flag) */
    TV_ONLINE_SESSION_LEAVE = 0x002a4560u,/* online_session_leave() */
    TV_ONLINE_SESSION_TEARDOWN = 0x002a3ea0u, /* online_session_teardown() */
    TV_CLEAR_MATCH_ROLE = 0x002949d0u,    /* clear_match_role() */

    /* Live page ids (g_live_page_table 0x7c0040) and DOA ONLINE frontend mode. */
    TV_GAME_MODE_LIVE = 21u,
    TV_PAGE_MAIN_MENU = 2,
    TV_PAGE_SEARCH_RESULTS = 5,
    TV_PAGE_FRIEND_LIST = 7,
    TV_PAGE_SESSION_LOBBY = 21,

    TV_MATCH_ROLE_LOBBY = 1u,
    TV_MATCH_ROLE_ACTIVE = 4u,
    TV_MATCH_ROLE_FIGHT = 5u,
};

bool recomp_live_tv_guest_ready(void);
uint32_t recomp_live_tv_shadow_host_ina(void);
uint32_t recomp_live_tv_placeholder_ina(void);
bool recomp_live_tv_is_shadow_ina(uint32_t virtual_ina);
uint64_t recomp_live_tv_shadow_slot0_xuid(const RecompLiveTvState *state,
    const RecompLiveUser *local_user);

/* Runs body (the lobby list's frame) with the shadow placeholder and the local
   spectator compacted out of g_session_players, then restores the table. Any
   other table runs body unchanged. */
void recomp_live_tv_with_visible_roster(void (*body)(void));

/* Gives each listed player the grade its host published. A lobby row shows another
   player's grade from the profile record that player sends every member (packet
   type 0x15, kept by XUID in g_recent_players); a viewer is sent none. */
void recomp_live_tv_write_roster_grades(const RecompLiveTvState *state);

size_t recomp_live_tv_build_type2(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user);
size_t recomp_live_tv_build_type10(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user);
size_t recomp_live_tv_build_type14(uint8_t *out, size_t capacity, const RecompLiveTvState *state);
size_t recomp_live_tv_build_msg08_role(uint8_t *out, size_t capacity, uint8_t subtype,
    uint64_t host_xuid, uint32_t match_role, uint32_t seq);
size_t recomp_live_tv_wrap_msg10(uint8_t *out, size_t capacity, const uint8_t *record,
    uint32_t record_size, uint64_t sender_xuid, bool force_first_flag);

/* Guest RAM readers/writers for real lobby publishing and session join/leave. */
void recomp_live_tv_read_lobby_state(RecompLiveTvState *out);
uint16_t recomp_live_tv_build_msg10_header(uint8_t out[0x24], uint32_t *out_seq);
uint16_t recomp_live_tv_build_msg10_end(uint8_t out[0x19]);
void recomp_live_tv_trigger_session_join(const RecompLiveSession *session, bool shadow);
void recomp_live_tv_enter_lobby_page(void);
void recomp_live_tv_leave_guest_session(void);

#ifdef __cplusplus
}
#endif

#endif
