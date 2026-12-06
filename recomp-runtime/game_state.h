/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_GAME_STATE_H
#define DOA2U_RECOMP_GAME_STATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DOA2U guest state a netplay session reads. */

/* A Live fight predicts only while a round is live: the game-mode task in
   its match state (g_game_mode_state, 0x8a56d0, is 5), the fight not frozen
   by the pause menu (g_game_tasks_suspended, 0x8783c9), time left
   (g_round_timer_seconds, 0x87ae08) and both fighters' life (0x87ae54,
   stride 0x94) above 0. A KO or time-over ends it seconds before the save
   at the end of a match, so menus and saves run in lockstep, which never
   rewinds. */
bool recomp_game_round_live(void);
/* A Live match's two fighters. In a session the game's own lockstep picks them
   (g_lockstep_player0_id/player1_id, 0xf1a190/0xf1a198, valid while bit 0 of
   g_online_lockstep_flags 0xf0a548 is set), so a 3+ player lobby's fighters
   need not be the first two session slots: each participant XUID is resolved
   through the session slot table (g_session_player_record_ptrs 0xf192a8,
   count at 0xf099ec) to that member's sockaddr at +0x14 with sin_addr at
   +0x18. The local fighter is the one whose XUID is the local player's
   (g_local_xuid 0xf191f4); a player who is neither participant is a
   spectator and gets no pair, as does a flagged pair the runner cannot
   resolve. While bit 0 is clear, as the game does, slots 0 and 1 are the
   fighters, where the local member is the one
   whose XUID is the logged-on user's (g_online_users 0xf1cba8, +0) or that is
   marked at +0x2c. Writes the fighters' virtual addresses (network order) to
   local and opponent when not NULL. False when no pair can be named, cannot
   tell the local one, or gives both the same address (neither side could
   order the two players); the caller then keeps the game's own lockstep. */
bool recomp_game_live_fight_pair(uint32_t *local, uint32_t *opponent);

/* Where the game is, for the Live log: g_game_mode (0x878392), the frontend
   scene (g_frontend_scene_current 0xdf5dd8, an index into the table at
   g_frontend_scene_table_ptr 0xdf5e08), the Live page on top of each of the
   two page stacks live_page_apply_navigation (0x2aaf20) walks (the main one at
   0xf25208, and the one live_pages_update draws over it at 0xf25bc0; -1 for
   none, or while the stack's shown flag is clear outside the Live menus),
   g_session_player_count (0xf099ec), g_match_role (0xf09a44) and
   g_online_lockstep_flags (0xf0a548). */
typedef struct RecompGameLiveScreen {
    uint8_t game_mode;
    uint8_t scene;
    uint32_t scene_table;
    int32_t live_page;
    int32_t live_overlay;
    uint32_t session_players;
    uint32_t match_role;
    uint8_t lockstep_flags;
} RecompGameLiveScreen;

void recomp_game_live_screen(RecompGameLiveScreen *screen);
/* The page's update function in g_live_page_table (0x7c0040, 0x14 per page,
   the update at +8), without its live_ prefix and _update suffix; "none"
   outside the 27 pages. */
const char *recomp_game_live_page_name(int32_t page);
/* True for a Live page that writes the player's profile: voice_settings and
   volume_settings. The friend and recent player pages, any other page and -1
   (none) write nothing. */
bool recomp_game_live_page_saves(int32_t page);
/* True while such a page is on top of the overlay stack. Its save runs on the
   frame the page starts leaving, while it is still on top (the page pops 30
   frames later), so a session that closes its rollback window for as long as
   this holds writes the profile on a frame with every pad confirmed. */
bool recomp_game_live_overlay_saves(void);
/* The controller port the local player entered the menus with
   (g_frontend_active_pad, 0xdf57bc; 0..3, defaulting to 0 if out of range). */
uint32_t recomp_game_active_pad(void);
/* True while this console owns the Live session's host task handle
   (0xf1c93c, FUN_002a0bf0). */
bool recomp_game_live_is_host(void);
/* Looks up a session member by virtual address (network order) in
   g_session_player_record_ptrs. Writes its non-zero XUID and whether its
   g_session_players entry carries the host flag (bit 7 at 0xf09754 + slot*0x5e,
   FUN_00298cd0) when not NULL; returns false if not found or its XUID is 0. */
bool recomp_game_live_player_info(uint32_t virtual_ina, uint64_t *xuid, bool *is_host);
/* Chooses who should receive retail's type-6 player-left datagram when
   opponent_ina drops during a Live fight:
   - Host (recomp_game_live_is_host()): sets *handle_locally = true, returns 0.
   - Client whose non-host opponent dropped in a 3+ player lobby with a live
     host: sets *handle_locally = false and returns the host's virtual address
     so the host removes the opponent and broadcasts type 10 without the client
     hijacking hostship via FUN_002a29c0.
   - Client whose host opponent dropped: sets *handle_locally = true and returns
     0 when this console is the first remaining member in g_session_players
     (retail's slot-0 successor); otherwise sets *handle_locally = false and
     returns that first remaining member's virtual address so only one console
     migrates host.
   - Sets *handle_locally = false and returns 0 when no live target exists. */
uint32_t recomp_game_live_leave_target(uint32_t opponent_ina, bool *handle_locally);

#ifdef __cplusplus
}
#endif

#endif
