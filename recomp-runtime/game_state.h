/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_GAME_STATE_H
#define DOA2U_RECOMP_GAME_STATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DOA2U guest state a netplay session reads. */

/* True while the game-mode task is in its match state (g_game_mode_state,
   0x8a56d0, is 5). Leaving mode 5 ends a Live rollback session. */
bool recomp_game_in_fight(void);
/* A Live fight predicts only while a round is live: the game-mode task in
   its match state (recomp_game_in_fight), the fight not frozen
   by the pause menu (g_game_tasks_suspended, 0x8783c9), time left
   (g_round_timer_seconds, 0x87ae08) and both fighters' life (0x87ae54,
   stride 0x94) above 0. A KO or time-over ends it seconds before the save
   at the end of a match, so menus and saves run in lockstep, which never
   rewinds. */
bool recomp_game_round_live(void);
/* True while a human-played fight is active (including Sparring and Live
   matches) and no pause, Sparring, or Live overlay menu is open:
   g_game_mode_state (0x8a56d0) == 5, g_pause_menu_open (0x87ae02) == 0,
   Sparring settings menu (0xeb8672) == 0, g_battle_state (0x8a3968) is 2
   (fighting) or 3 (post-KO), not a demo scene (0x87d5a8), human players active
   (g_battle_players 0x8783a8 <= 1, excluding Watch, replay playback and online
   spectators), not a Watch/Replay mode (g_battle_game_mode 0x87cfa0 outside
   0xd..0x10), and no Live overlay page is shown. Used to scope controller
   button rebinds to fights so menus keep their standard pad layout. */
bool recomp_game_in_active_fight(void);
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
   (g_online_host_task 0xf1c93c, online_is_session_host 0x2a0bf0). */
bool recomp_game_live_is_host(void);
/* How to deliver retail's type-6 player-left datagram when opponent_ina drops
   during a Live fight:
   - NONE: opponent is absent (or XUID 0), or no live host/successor exists.
   - LOCAL: queue type 6 locally (this console owns g_online_host_task 0xf1c93c,
     or is the slot-0 successor in g_session_players when the host dropped).
   - FORWARD: send type 6 over the wire to target_ina (the live host in a 3+
     player lobby, or the slot-0 successor when the host dropped) so a non-host
     client never hijacks hostship via FUN_002a29c0. */
typedef enum RecompGameLiveLeaveKind {
    RECOMP_GAME_LIVE_LEAVE_NONE,
    RECOMP_GAME_LIVE_LEAVE_LOCAL,
    RECOMP_GAME_LIVE_LEAVE_FORWARD,
} RecompGameLiveLeaveKind;

typedef struct RecompGameLiveLeave {
    RecompGameLiveLeaveKind kind;
    uint64_t opponent_xuid;
    uint32_t target_ina; /* virtual address (network order) when kind == FORWARD */
} RecompGameLiveLeave;

RecompGameLiveLeave recomp_game_live_leave_action(uint32_t opponent_ina);

#ifdef __cplusplus
}
#endif

#endif
