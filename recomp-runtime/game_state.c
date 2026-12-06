/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_state.h"

#include "runtime.h"

#include <string.h>

bool recomp_game_round_live(void)
{
    if (*recomp_memory(0x008a56d0u, 1u) != 5u || *recomp_memory(0x008783c9u, 1u) != 0u ||
        *recomp_memory(0x0087ae08u, 1u) == 0u)
        return false;
    for (uint32_t side = 0u; side < 2u; ++side) {
        const uint8_t *life = recomp_memory(0x0087ae54u + side * 0x94u, 2u);
        if ((int16_t)(life[0] | life[1] << 8) <= 0) return false;
    }
    return true;
}

/* One session player's record (g_session_player_records 0xf0a5a0, 8 x 0x30):
   XUID at +0, the peer's sockaddr at +0x14 with sin_addr at +0x18, and +0x2c
   marks the local player. g_session_player_record_ptrs (0xf192a8, 8 slots)
   points at one record per session slot, and g_session_player_count (0xf099ec)
   says how many. */
enum {
    SESSION_PLAYERS = 0x00f192a8u,
    SESSION_PLAYER_COUNT = 0x00f099ecu,
    SESSION_PLAYER0_FLAGS = 0x00f09754u, /* g_session_players[0] + 0x5c, bit 7 = host (FUN_00298cd0) */
    SESSION_PLAYER_STRIDE = 0x5eu,
    SESSION_PLAYER_XUID = 0x00u,
    SESSION_PLAYER_SOCKADDR = 0x14u,
    SESSION_PLAYER_SOCKADDR_INA = 0x18u,
    SESSION_PLAYER_LOCAL = 0x2cu,
    SESSION_SLOTS = 8u,
    ONLINE_USERS = 0x00f1cba8u, /* g_online_users: XONLINE_USER records, XUID at +0 */
    LOCAL_XUID = 0x00f191f4u,   /* g_local_xuid, 8 bytes */
    /* The game's own lockstep participants, XUIDs refreshed from the session
       table whenever g_match_role (0xf09a44) changes, and bit 0 of the flags
       marking them usable (online_lockstep_update_flags, 0x29df60). */
    LOCKSTEP_FLAGS = 0x00f0a548u,   /* g_online_lockstep_flags */
    LOCKSTEP_PLAYER0 = 0x00f1a190u, /* g_lockstep_player0_id, 8 bytes */
    LOCKSTEP_PLAYER1 = 0x00f1a198u, /* g_lockstep_player1_id, 8 bytes */
    FIGHTER_SLOTS = 2u,
};

static uint64_t read_xuid(uint32_t address)
{
    uint64_t xuid;
    memcpy(&xuid, recomp_memory(address, sizeof xuid), sizeof xuid);
    return xuid;
}

/* The virtual address of the session member with this XUID, or 0. A XUID on
   two records with different addresses names no one: the two sides could pick
   different records and swap the pads. */
static uint32_t session_player_address(uint64_t xuid)
{
    uint32_t count = *recomp_memory_u32(SESSION_PLAYER_COUNT);
    if (count > SESSION_SLOTS) count = SESSION_SLOTS;
    uint32_t found = 0u;
    for (uint32_t slot = 0u; slot < count; ++slot) {
        const uint32_t member = *recomp_memory_u32(SESSION_PLAYERS + 4u * slot);
        if (member == 0u || read_xuid(member + SESSION_PLAYER_XUID) != xuid) continue;
        const uint32_t ina = *recomp_memory_u32(member + SESSION_PLAYER_SOCKADDR_INA);
        if (ina == 0u || ina == found) continue;
        if (found != 0u) return 0u;
        found = ina;
    }
    return found;
}

/* The pair the game's own lockstep picked, which in a 3+ player session need
   not be slots 0 and 1. Sets flagged while bit 0 of the lockstep flags names
   that pair; the game then never reads the slots (online_get_local_player_slot
   0x298f70 answers -1 for a local XUID matching neither participant), so the
   caller must not fall back to them. False when it cannot name both, or the
   local player is neither participant (a spectator). */
static bool lockstep_fight_pair(uint32_t *local, uint32_t *opponent, bool *flagged)
{
    if ((*recomp_memory(LOCKSTEP_FLAGS, 1u) & 1u) == 0u) return false;
    *flagged = true;
    const uint64_t first = read_xuid(LOCKSTEP_PLAYER0);
    const uint64_t second = read_xuid(LOCKSTEP_PLAYER1);
    if (first == 0u || second == 0u) return false;
    const uint32_t first_ina = session_player_address(first);
    const uint32_t second_ina = session_player_address(second);
    /* Two fighters at one address cannot be ordered into two players: both
       sides would pick the same index and swap the pads. */
    if (first_ina == 0u || second_ina == 0u || first_ina == second_ina) return false;
    const uint64_t user = read_xuid(LOCAL_XUID);
    if (user == first) {
        if (local != NULL) *local = first_ina;
        if (opponent != NULL) *opponent = second_ina;
        return true;
    }
    if (user == second) {
        if (local != NULL) *local = second_ina;
        if (opponent != NULL) *opponent = first_ina;
        return true;
    }
    return false;
}

/* The two-player layout: slots 0 and 1 hold the fighters. */
static bool slot_fight_pair(uint32_t *local, uint32_t *opponent)
{
    uint64_t user;
    memcpy(&user, recomp_memory(ONLINE_USERS, sizeof user), sizeof user);
    uint32_t address[FIGHTER_SLOTS] = {0u, 0u};
    bool mine[FIGHTER_SLOTS] = {false, false};
    unsigned fighters = 0u;
    for (uint32_t slot = 0u; slot < FIGHTER_SLOTS; ++slot) {
        const uint32_t member = *recomp_memory_u32(SESSION_PLAYERS + 4u * slot);
        if (member == 0u) continue;
        const uint32_t ina = *recomp_memory_u32(member + SESSION_PLAYER_SOCKADDR_INA);
        if (ina == 0u) continue;
        uint64_t xuid;
        memcpy(&xuid, recomp_memory(member + SESSION_PLAYER_XUID, sizeof xuid), sizeof xuid);
        address[fighters] = ina;
        /* Two marks of the local member: the logged-on XUID and the game's own
           byte at +0x2c. Exactly one fighter carries them while both are in
           the match; the other reads zero either way. */
        mine[fighters] = (user != 0u && xuid == user) || *recomp_memory(member + SESSION_PLAYER_LOCAL, 1u) != 0u;
        ++fighters;
    }
    if (fighters != FIGHTER_SLOTS || mine[0] == mine[1] || address[0] == address[1]) return false;
    const unsigned own = mine[0] ? 0u : 1u;
    if (local != NULL) *local = address[own];
    if (opponent != NULL) *opponent = address[1u - own];
    return true;
}

enum {
    GAME_MODE = 0x00878392u,
    FRONTEND_SCENE = 0x00df5dd8u,
    FRONTEND_SCENE_TABLE = 0x00df5e08u,
    /* Two page stacks share one layout: the pages at +0, the top's index at
       +0x96 (a signed byte; the 32 dwords end at +0x80) and a flag at +0x9c
       that live_page_apply_navigation sets while a page is up. The main one
       (frontend_online_select_enabled reads its flag), and the one
       live_pages_update draws over it (friends, voice and settings pages). */
    LIVE_PAGES = 0x00f25208u,
    LIVE_OVERLAY_PAGES = 0x00f25bc0u,
    LIVE_PAGE_INDEX = 0x96u,
    LIVE_PAGE_SHOWN = 0x9cu,
    LIVE_PAGE_STACK = 0x20u,
    /* Indices into LIVE_PAGE_NAMES: the two settings pages that edit the
       profile (voice effect and speaker at +0xabf4, volumes at +0xabf0).
       live_voice_settings_update calls profile_main_save on the frame it
       starts leaving, 30 frames before the stack pops the page, so the write
       lands while the page is still on top. */
    LIVE_PAGE_VOICE_SETTINGS = 16,
    LIVE_PAGE_VOLUME_SETTINGS = 17,
    MATCH_ROLE = 0x00f09a44u,
    FRONTEND_ACTIVE_PAD = 0x00df57bcu, /* g_frontend_active_pad (get_frontend_active_pad 0x137910) */
    ONLINE_HOST_TASK = 0x00f1c93cu,    /* non-zero while this console hosts the session (FUN_002a0bf0) */
};

static const char *const LIVE_PAGE_NAMES[] = {
    "account_select", "logon_status", "main_menu", "join_pending", "search_setup", "search_results",
    "join_setup", "friend_list", "friend_detail", "friend_voice_mail", "friend_feedback",
    "recent_player_list", "recent_player_detail", "recent_player_confirm", "recent_player_voice_mail",
    "recent_player_feedback", "voice_settings", "volume_settings", "ranking_select", "ranking_list",
    "player_slots", "session_lobby", "session_menu", "session_settings", "match_setup", "match_wait",
    "ranking_resume",
};

static int32_t live_top_page(uint32_t stack)
{
    const int8_t index = (int8_t)*recomp_memory(stack + LIVE_PAGE_INDEX, 1u);
    if (*recomp_memory(stack + LIVE_PAGE_SHOWN, 1u) == 0u || index < 0 || (uint32_t)index >= LIVE_PAGE_STACK)
        return -1;
    const int32_t page = (int32_t)*recomp_memory_u32(stack + 4u * (uint32_t)index);
    return page >= 0 && page < (int32_t)(sizeof LIVE_PAGE_NAMES / sizeof *LIVE_PAGE_NAMES) ? page : -1;
}

void recomp_game_live_screen(RecompGameLiveScreen *screen)
{
    screen->game_mode = *recomp_memory(GAME_MODE, 1u);
    screen->scene = *recomp_memory(FRONTEND_SCENE, 1u);
    screen->scene_table = *recomp_memory_u32(FRONTEND_SCENE_TABLE);
    screen->live_page = live_top_page(LIVE_PAGES);
    screen->live_overlay = live_top_page(LIVE_OVERLAY_PAGES);
    screen->session_players = *recomp_memory_u32(SESSION_PLAYER_COUNT);
    screen->match_role = *recomp_memory_u32(MATCH_ROLE);
    screen->lockstep_flags = *recomp_memory(LOCKSTEP_FLAGS, 1u);
}

const char *recomp_game_live_page_name(int32_t page)
{
    if (page < 0 || page >= (int32_t)(sizeof LIVE_PAGE_NAMES / sizeof *LIVE_PAGE_NAMES)) return "none";
    return LIVE_PAGE_NAMES[page];
}

bool recomp_game_live_page_saves(int32_t page)
{
    return page == LIVE_PAGE_VOICE_SETTINGS || page == LIVE_PAGE_VOLUME_SETTINGS;
}

bool recomp_game_live_overlay_saves(void)
{
    return recomp_game_live_page_saves(live_top_page(LIVE_OVERLAY_PAGES));
}

uint32_t recomp_game_active_pad(void)
{
    const uint8_t pad = *recomp_memory(FRONTEND_ACTIVE_PAD, 1u);
    return pad < 4u ? (uint32_t)pad : 0u;
}

bool recomp_game_live_is_host(void)
{
    return *recomp_memory_u32(ONLINE_HOST_TASK) != 0u;
}

static bool session_slot_is_host(uint32_t slot)
{
    return (*recomp_memory(SESSION_PLAYER0_FLAGS + slot * SESSION_PLAYER_STRIDE, 1u) & 0x80u) != 0u;
}

static bool session_member_is_local(uint32_t member)
{
    if (*recomp_memory(member + SESSION_PLAYER_LOCAL, 1u) != 0u) return true;
    const uint64_t xuid = read_xuid(member + SESSION_PLAYER_XUID);
    if (xuid == 0u) return false;
    const uint64_t local_xuid = read_xuid(LOCAL_XUID);
    if (local_xuid != 0u && xuid == local_xuid) return true;
    const uint64_t online_user = read_xuid(ONLINE_USERS);
    return online_user != 0u && xuid == online_user;
}

bool recomp_game_live_player_info(uint32_t virtual_ina, uint64_t *xuid, bool *is_host)
{
    if (virtual_ina == 0u) return false;
    uint32_t count = *recomp_memory_u32(SESSION_PLAYER_COUNT);
    if (count > SESSION_SLOTS) count = SESSION_SLOTS;
    for (uint32_t slot = 0u; slot < count; ++slot) {
        const uint32_t member = *recomp_memory_u32(SESSION_PLAYERS + 4u * slot);
        if (member == 0u) continue;
        if (*recomp_memory_u32(member + SESSION_PLAYER_SOCKADDR_INA) != virtual_ina) continue;
        const uint64_t id = read_xuid(member + SESSION_PLAYER_XUID);
        if (id == 0u) return false;
        if (xuid != NULL) *xuid = id;
        if (is_host != NULL) *is_host = session_slot_is_host(slot);
        return true;
    }
    return false;
}

uint32_t recomp_game_live_leave_target(uint32_t opponent_ina, bool *handle_locally)
{
    if (handle_locally != NULL) *handle_locally = false;
    if (opponent_ina == 0u) return 0u;
    if (recomp_game_live_is_host()) {
        if (handle_locally != NULL) *handle_locally = true;
        return 0u;
    }
    uint32_t count = *recomp_memory_u32(SESSION_PLAYER_COUNT);
    if (count > SESSION_SLOTS) count = SESSION_SLOTS;
    uint32_t host_ina = 0u;
    for (uint32_t slot = 0u; slot < count; ++slot) {
        if (!session_slot_is_host(slot)) continue;
        const uint32_t member = *recomp_memory_u32(SESSION_PLAYERS + 4u * slot);
        if (member == 0u) continue;
        /* Local slot still carries the host bit while ONLINE_HOST_TASK is 0 (mid-teardown):
           do not target our own address or queue locally into host migration. */
        if (session_member_is_local(member)) return 0u;
        const uint32_t ina = *recomp_memory_u32(member + SESSION_PLAYER_SOCKADDR_INA);
        if (ina != 0u) {
            host_ina = ina;
            break;
        }
    }
    if (host_ina == 0u) return 0u;
    if (host_ina != opponent_ina) return host_ina;
    /* The dropped opponent was the host: only the first remaining member in
       g_session_players should handle type 6 and call FUN_002a29c0 to migrate
       the session, matching retail's slot-0 election (FUN_00293610). */
    for (uint32_t slot = 0u; slot < count; ++slot) {
        const uint32_t member = *recomp_memory_u32(SESSION_PLAYERS + 4u * slot);
        if (member == 0u) continue;
        const uint32_t ina = *recomp_memory_u32(member + SESSION_PLAYER_SOCKADDR_INA);
        if (ina == opponent_ina) continue;
        if (session_member_is_local(member)) {
            if (handle_locally != NULL) *handle_locally = true;
            return 0u;
        }
        return ina;
    }
    return 0u;
}

bool recomp_game_live_fight_pair(uint32_t *local, uint32_t *opponent)
{
    bool flagged = false;
    if (lockstep_fight_pair(local, opponent, &flagged)) return true;
    /* A flagged pair the runner cannot use names no fighters: a spectator, or
       a participant gone from the table. The slots would roll back someone
       else's fight. */
    if (flagged) return false;
    /* Without the lockstep pair the game itself takes slots 0 and 1 as the
       fighters and the slot marked at +0x2c as the local one
       (online_get_local_player_slot 0x298f70), in a lobby of any size. A
       spectator sits outside slots 0 and 1, so neither slot carries its
       marks and the slots name no local fighter. */
    return slot_fight_pair(local, opponent);
}
