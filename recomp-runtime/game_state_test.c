/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Synthetic test for game_state.c's Live screen read: the Live page on top of
   the page stack, the page names, and the fields the Live log prints. */

#include "game_state.h"

#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "game_state_test: %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= RECOMP_XBOX_RAM_SIZE || width > RECOMP_XBOX_RAM_SIZE - address) {
        fprintf(stderr, "game_state_test: guest address %08x+%zu is outside guest RAM\n", address, width);
        abort();
    }
    return recomp_fast_ram + address;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

static void put32(uint32_t address, uint32_t value) { memcpy(recomp_memory(address, 4u), &value, 4u); }

static void test_screen(void)
{
    RecompGameLiveScreen screen;
    *recomp_memory(0x00878392u, 1u) = 8u; /* g_game_mode */
    *recomp_memory(0x00df5dd8u, 1u) = 12u;
    put32(0x00df5e08u, 0x00442190u);
    put32(0x00f099ecu, 2u);
    put32(0x00f09a44u, 4u);
    *recomp_memory(0x00f0a548u, 1u) = 0x01u;
    /* Outside the Live menus the zeroed stacks name page 0, but nothing is shown. */
    recomp_game_live_screen(&screen);
    CHECK(screen.live_page == -1);
    CHECK(screen.live_overlay == -1);
    /* The main stack two pages deep, the main menu then the session lobby on
       top, and the friend list over it. */
    put32(0x00f25208u, 2u);
    put32(0x00f2520cu, 21u);
    *recomp_memory(0x00f2529eu, 1u) = 1u;
    *recomp_memory(0x00f252a4u, 1u) = 1u;
    put32(0x00f25bc0u, 7u);
    *recomp_memory(0x00f25c5cu, 1u) = 1u;
    recomp_game_live_screen(&screen);
    CHECK(screen.game_mode == 8u);
    CHECK(screen.scene == 12u);
    CHECK(screen.scene_table == 0x00442190u);
    CHECK(screen.live_page == 21);
    CHECK(strcmp(recomp_game_live_page_name(screen.live_page), "session_lobby") == 0);
    CHECK(screen.live_overlay == 7);
    CHECK(screen.session_players == 2u);
    CHECK(screen.match_role == 4u);
    CHECK(screen.lockstep_flags == 0x01u);

    /* No page: the stack index is -1. */
    *recomp_memory(0x00f2529eu, 1u) = 0xffu;
    recomp_game_live_screen(&screen);
    CHECK(screen.live_page == -1);
    CHECK(strcmp(recomp_game_live_page_name(screen.live_page), "none") == 0);

    /* A page id past the table reads as none, not as a name past the end. */
    *recomp_memory(0x00f2529eu, 1u) = 0u;
    put32(0x00f25208u, 0x1cu);
    recomp_game_live_screen(&screen);
    CHECK(screen.live_page == -1);
    CHECK(strcmp(recomp_game_live_page_name(26), "ranking_resume") == 0);
    CHECK(strcmp(recomp_game_live_page_name(27), "none") == 0);
}

/* The pages that write the profile are the voice and volume settings, and only
   while one is on top of the overlay stack. */
static void test_overlay_saves(void)
{
    memset(recomp_fast_ram + 0x00f25bc0u, 0, 0xa0u);
    CHECK(!recomp_game_live_overlay_saves()); /* no overlay: the shown flag is clear */
    *recomp_memory(0x00f25c5cu, 1u) = 1u;     /* shown, index 0 */

    put32(0x00f25bc0u, 16u);
    CHECK(strcmp(recomp_game_live_page_name(16), "voice_settings") == 0);
    CHECK(recomp_game_live_overlay_saves());
    put32(0x00f25bc0u, 17u);
    CHECK(strcmp(recomp_game_live_page_name(17), "volume_settings") == 0);
    CHECK(recomp_game_live_overlay_saves());
    put32(0x00f25bc0u, 7u); /* friend_list */
    CHECK(!recomp_game_live_overlay_saves());
    put32(0x00f25bc0u, 11u); /* recent_player_list */
    CHECK(!recomp_game_live_overlay_saves());
    put32(0x00f25bc0u, 15u); /* recent_player_feedback, next to the settings pages */
    CHECK(!recomp_game_live_overlay_saves());
    put32(0x00f25bc0u, 18u); /* ranking_select */
    CHECK(!recomp_game_live_overlay_saves());

    /* A settings page under another one is not on top. */
    put32(0x00f25bc0u, 16u);
    put32(0x00f25bc4u, 7u);
    *recomp_memory(0x00f25c56u, 1u) = 1u;
    CHECK(!recomp_game_live_overlay_saves());
    *recomp_memory(0x00f25c56u, 1u) = 0u;
    CHECK(recomp_game_live_overlay_saves());
    /* The shown flag clear (the page popped): nothing is open. */
    *recomp_memory(0x00f25c5cu, 1u) = 0u;
    CHECK(!recomp_game_live_overlay_saves());

    /* The main page stack never counts: only the overlay stack writes. */
    put32(0x00f25208u, 16u);
    *recomp_memory(0x00f2529eu, 1u) = 0u;
    *recomp_memory(0x00f252a4u, 1u) = 1u;
    CHECK(!recomp_game_live_overlay_saves());

    CHECK(!recomp_game_live_page_saves(-1));
    CHECK(!recomp_game_live_page_saves(15));
    CHECK(recomp_game_live_page_saves(16));
    CHECK(recomp_game_live_page_saves(17));
    CHECK(!recomp_game_live_page_saves(18));
    CHECK(!recomp_game_live_page_saves(99));
}

static void test_active_pad_and_session_members(void)
{
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    CHECK(!recomp_game_in_fight());
    *recomp_memory(0x008a56d0u, 1u) = 5u;
    CHECK(recomp_game_in_fight());

    *recomp_memory(0x00df57bcu, 1u) = 0u;
    CHECK(recomp_game_active_pad() == 0u);
    *recomp_memory(0x00df57bcu, 1u) = 2u;
    CHECK(recomp_game_active_pad() == 2u);
    *recomp_memory(0x00df57bcu, 1u) = 4u; /* out of range falls back to 0 */
    CHECK(recomp_game_active_pad() == 0u);

    /* Two session records at 0x00f0a5a0 (stride 0x30): slot 0 host (bit 7 at 0xf09754), slot 1 client. */
    put32(0x00f099ecu, 2u);
    put32(0x00f192a8u, 0x00f0a5a0u);
    put32(0x00f192acu, 0x00f0a5d0u);
    const uint64_t host_xuid = 0x0009111122223333ull;
    const uint64_t peer_xuid = 0x0009444455556666ull;
    const uint64_t third_xuid = 0x0009777788889999ull;
    memcpy(recomp_memory(0x00f0a5a0u, 8u), &host_xuid, 8u);
    put32(0x00f0a5a0u + 0x18u, 0x0100000au);
    *recomp_memory(0x00f09754u, 1u) = 0x80u;
    memcpy(recomp_memory(0x00f0a5d0u, 8u), &peer_xuid, 8u);
    put32(0x00f0a5d0u + 0x18u, 0x0200000au);
    *recomp_memory(0x00f09754u + 0x5eu, 1u) = 0x00u;

    /* Host sees client drop -> local type 6 with opponent's XUID; unknown/zero opponent -> none. */
    put32(0x00f1c93cu, 0x1234u);
    RecompGameLiveLeave leave = recomp_game_live_leave_action(0x0200000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_LOCAL && leave.opponent_xuid == peer_xuid && leave.target_ina == 0u);
    CHECK(recomp_game_live_leave_action(0x0300000au).kind == RECOMP_GAME_LIVE_LEAVE_NONE);
    CHECK(recomp_game_live_leave_action(0u).kind == RECOMP_GAME_LIVE_LEAVE_NONE);

    /* 3-player lobby after rotation: client A in slot 0 (local), client B in slot 1, host H in slot 2. */
    put32(0x00f099ecu, 3u);
    put32(0x00f192a8u, 0x00f0a5a0u);
    put32(0x00f192acu, 0x00f0a5d0u);
    put32(0x00f192b0u, 0x00f0a600u);
    memcpy(recomp_memory(0x00f0a5a0u, 8u), &peer_xuid, 8u);
    put32(0x00f0a5a0u + 0x18u, 0x0200000au);
    *recomp_memory(0x00f0a5a0u + 0x2cu, 1u) = 1u; /* local */
    *recomp_memory(0x00f09754u, 1u) = 0x00u;
    memcpy(recomp_memory(0x00f0a5d0u, 8u), &third_xuid, 8u);
    put32(0x00f0a5d0u + 0x18u, 0x0300000au);
    *recomp_memory(0x00f0a5d0u + 0x2cu, 1u) = 0u;
    *recomp_memory(0x00f09754u + 0x5eu, 1u) = 0x00u;
    memcpy(recomp_memory(0x00f0a600u, 8u), &host_xuid, 8u);
    put32(0x00f0a600u + 0x18u, 0x0100000au);
    *recomp_memory(0x00f0a600u + 0x2cu, 1u) = 0u;
    *recomp_memory(0x00f09754u + 2u * 0x5eu, 1u) = 0x80u; /* host rotated to slot 2 */

    /* Non-host client A sees non-host opponent B drop: forward type 6 to live host H in slot 2. */
    put32(0x00f1c93cu, 0u);
    leave = recomp_game_live_leave_action(0x0300000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_FORWARD && leave.opponent_xuid == third_xuid &&
        leave.target_ina == 0x0100000au);

    /* Host itself always handles locally. */
    put32(0x00f1c93cu, 0x1234u);
    leave = recomp_game_live_leave_action(0x0300000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_LOCAL && leave.opponent_xuid == third_xuid);

    /* Client A (slot 0) sees host H drop: A is slot-0 successor -> handle locally. */
    put32(0x00f1c93cu, 0u);
    leave = recomp_game_live_leave_action(0x0100000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_LOCAL && leave.opponent_xuid == host_xuid);

    /* Client B (slot 1, local) sees host H (slot 0) drop -> B becomes slot 0 -> handle locally. */
    *recomp_memory(0x00f09754u, 1u) = 0x80u;
    *recomp_memory(0x00f09754u + 2u * 0x5eu, 1u) = 0x00u;
    *recomp_memory(0x00f0a5a0u + 0x2cu, 1u) = 0u;
    *recomp_memory(0x00f0a5d0u + 0x2cu, 1u) = 1u;
    leave = recomp_game_live_leave_action(0x0200000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_LOCAL && leave.opponent_xuid == peer_xuid);

    /* Client C (slot 2, local) sees host H (slot 1) drop while spectator S sits in slot 0 -> forward to S. */
    *recomp_memory(0x00f09754u, 1u) = 0x00u;
    *recomp_memory(0x00f09754u + 0x5eu, 1u) = 0x80u;
    *recomp_memory(0x00f0a5d0u + 0x2cu, 1u) = 0u;
    *recomp_memory(0x00f0a600u + 0x2cu, 1u) = 1u;
    leave = recomp_game_live_leave_action(0x0300000au);
    CHECK(leave.kind == RECOMP_GAME_LIVE_LEAVE_FORWARD && leave.opponent_xuid == third_xuid &&
        leave.target_ina == 0x0200000au);

    /* No host bit anywhere in the table (host migration already in flight) -> do nothing. */
    *recomp_memory(0x00f09754u + 0x5eu, 1u) = 0x00u;
    CHECK(recomp_game_live_leave_action(0x0300000au).kind == RECOMP_GAME_LIVE_LEAVE_NONE);

    /* Local slot still carries the host bit while ONLINE_HOST_TASK is 0 (mid-teardown) -> do not target self. */
    *recomp_memory(0x00f09754u + 2u * 0x5eu, 1u) = 0x80u;
    CHECK(recomp_game_live_leave_action(0x0300000au).kind == RECOMP_GAME_LIVE_LEAVE_NONE);
}

static void test_in_fight(void)
{
    memset(recomp_fast_ram, 0, RECOMP_XBOX_RAM_SIZE);
    CHECK(!recomp_game_in_active_fight()); /* boot/frontend */

    /* Active human fight: mode state 5, battle state 2, unpaused, 1P vs CPU (Story). */
    *recomp_memory(0x008a56d0u, 1u) = 5u; /* g_game_mode_state */
    *recomp_memory(0x0087ae02u, 1u) = 0u; /* g_pause_menu_open */
    *recomp_memory(0x0087d5a8u, 1u) = 0u; /* battle_is_demo_scene */
    *recomp_memory(0x008783a8u, 1u) = 0u; /* g_battle_players */
    *recomp_memory(0x0087cfa0u, 1u) = 3u; /* g_battle_game_mode: Story */
    put32(0x008a3968u, 2u);               /* g_battle_state: active fight */
    CHECK(recomp_game_in_active_fight());

    /* Post-KO slow-mo window (state 3), 2P/Online (g_battle_players == 1), Sparring (9/10). */
    put32(0x008a3968u, 3u);
    *recomp_memory(0x008783a8u, 1u) = 1u;
    *recomp_memory(0x0087cfa0u, 1u) = 9u;
    CHECK(recomp_game_in_active_fight());

    /* Pause menu and Sparring settings menu drop out of fight. */
    *recomp_memory(0x0087ae02u, 1u) = 1u;
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x0087ae02u, 1u) = 0u;
    *recomp_memory(0x00eb8672u, 1u) = 1u;
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x00eb8672u, 1u) = 0u;
    CHECK(recomp_game_in_active_fight());

    /* Intro (1), KO replay (4), round result/continue (5), online spectator wait (6) are not fights. */
    const uint32_t non_fight_states[] = {0u, 1u, 4u, 5u, 6u};
    for (size_t i = 0; i < sizeof non_fight_states / sizeof non_fight_states[0]; ++i) {
        put32(0x008a3968u, non_fight_states[i]);
        CHECK(!recomp_game_in_active_fight());
    }
    put32(0x008a3968u, 2u);

    /* Demo scene, Watch/Spectator/Title-demo players, Watch/Replay modes, and Live overlay menus. */
    *recomp_memory(0x0087d5a8u, 1u) = 1u;
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x0087d5a8u, 1u) = 0u;

    *recomp_memory(0x008783a8u, 1u) = 2u; /* Watch */
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x008783a8u, 1u) = 3u; /* Online spectator */
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x008783a8u, 1u) = 1u;

    *recomp_memory(0x0087cfa0u, 1u) = 0xdu; /* Watch / Replay */
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x0087cfa0u, 1u) = 5u; /* Versus */

    put32(0x00f25bc0u, 7u); /* Live overlay friend_list */
    *recomp_memory(0x00f25c5cu, 1u) = 1u;
    CHECK(!recomp_game_in_active_fight());
    *recomp_memory(0x00f25c5cu, 1u) = 0u;
    CHECK(recomp_game_in_active_fight());

    /* Frontend (4) and post-match screens (6..9) are not fights. */
    const uint8_t non_match_modes[] = {4u, 6u, 7u, 8u, 9u};
    for (size_t i = 0; i < sizeof non_match_modes / sizeof non_match_modes[0]; ++i) {
        *recomp_memory(0x008a56d0u, 1u) = non_match_modes[i];
        CHECK(!recomp_game_in_active_fight());
    }
}

int main(void)
{
    recomp_fast_ram = calloc(1u, RECOMP_XBOX_RAM_SIZE);
    if (recomp_fast_ram == NULL) return 1;
    test_screen();
    test_overlay_saves();
    test_active_pad_and_session_members();
    test_in_fight();
    free(recomp_fast_ram);
    if (failures != 0) {
        fprintf(stderr, "game_state_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("game_state_test: all checks passed\n");
    return 0;
}
