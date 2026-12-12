/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv_shadow.h"

#include "game_state.h"
#include "kernel_abi.h"
#include "live_transport.h"
#include "netplay_wire.h"
#include "runtime.h"

#include <stdio.h>
#include <string.h>

/* Dedicated shadow-host virtual subnet (10.254.254.1..8) so slotless spectating
   never touches any real peer's virtual address or triggers peer introduction. */
static const uint64_t TV_PLACEHOLDER_XUID = 0x0009000000000001ull;
static const uint8_t TV_SHADOW_HOST_INA[4] = {10u, 254u, 254u, 1u};
static const uint8_t TV_PLACEHOLDER_INA[4] = {10u, 254u, 254u, 2u};

static void put64le(uint8_t *out, uint64_t value)
{
    for (unsigned i = 0u; i < 8u; ++i) out[i] = (uint8_t)(value >> (8u * i));
}

bool recomp_live_tv_guest_ready(void)
{
    return recomp_fast_ram != NULL || recomp_runtime.memory_region_count != 0u;
}

static uint32_t shadow_slot_ina(uint8_t slot)
{
    uint8_t b[4] = {10u, 254u, 254u, (uint8_t)(1u + slot)};
    uint32_t ina = 0u;
    memcpy(&ina, b, 4u);
    return ina;
}

uint32_t recomp_live_tv_shadow_host_ina(void)
{
    uint32_t ina = 0u;
    memcpy(&ina, TV_SHADOW_HOST_INA, 4u);
    return ina;
}

uint32_t recomp_live_tv_placeholder_ina(void)
{
    uint32_t ina = 0u;
    memcpy(&ina, TV_PLACEHOLDER_INA, 4u);
    return ina;
}

bool recomp_live_tv_is_shadow_ina(uint32_t virtual_ina)
{
    uint8_t b[4];
    memcpy(b, &virtual_ina, 4u);
    return b[0] == 10u && b[1] == 254u && b[2] == 254u && b[3] >= 1u && b[3] <= 8u;
}

static void fill_xnaddr(uint8_t xnaddr[0x24], uint32_t virtual_ina, uint64_t xuid)
{
    memset(xnaddr, 0, 0x24u);
    memcpy(xnaddr + 0x00, &virtual_ina, 4u);
    memcpy(xnaddr + 0x04, &virtual_ina, 4u);
    const uint16_t port_be = (uint16_t)(((1000u & 0xffu) << 8) | (1000u >> 8));
    memcpy(xnaddr + 0x08, &port_be, 2u);
    xnaddr[0x0a] = 0x00u;
    xnaddr[0x0b] = 0x50u;
    xnaddr[0x0c] = 0xf2u;
    xnaddr[0x0d] = (uint8_t)xuid;
    xnaddr[0x0e] = (uint8_t)(xuid >> 8);
    xnaddr[0x0f] = (uint8_t)(xuid >> 16);
}

static void fill_real_xnaddr(uint8_t xnaddr[0x24], const RecompLiveAddress *address)
{
    memset(xnaddr, 0, 0x24u);
    memcpy(xnaddr + 0x00, &address->virtual_ina, 4u);
    memcpy(xnaddr + 0x04, &address->virtual_ina, 4u);
    const uint16_t port = address->port != 0u ? address->port : 1000u;
    const uint16_t port_be = (uint16_t)(((port & 0xffu) << 8) | (port >> 8));
    memcpy(xnaddr + 0x08, &port_be, 2u);
    memcpy(xnaddr + 0x0a, address->mac, 6u);
}

static void fill_player_slot(uint8_t slot[TV_SESSION_PLAYER_BYTES], uint64_t xuid, uint32_t virtual_ina,
    const char *gamertag, uint8_t flags, uint8_t grade)
{
    memset(slot, 0, TV_SESSION_PLAYER_BYTES);
    fill_xnaddr(slot, virtual_ina, xuid);
    put64le(slot + 0x24u, xuid);
    const char *name = (gamertag != NULL && gamertag[0] != '\0') ? gamertag : "PLAYER";
    size_t len = 0u;
    while (len < 15u && name[len] != '\0') {
        slot[0x2cu + len] = (uint8_t)name[len];
        slot[0x3cu + 2u * len] = (uint8_t)name[len];
        slot[0x3cu + 2u * len + 1u] = 0u;
        ++len;
    }
    slot[0x5cu] = flags;
    slot[0x5du] = grade;
}

/* Seats the unused player named xuid, else the first unused player, else a placeholder. */
static void seat_fighter(RecompLiveTvPlayer *out, const RecompLiveTvState *state, uint8_t src_count,
    bool used[RECOMP_LIVE_TV_MAX_PLAYERS], uint64_t xuid, const char *placeholder_name)
{
    int idx = -1;
    for (uint8_t i = 0u; i < src_count && idx < 0; ++i)
        if (!used[i] && xuid != 0u && state->players[i].xuid == xuid) idx = (int)i;
    for (uint8_t i = 0u; i < src_count && idx < 0; ++i)
        if (!used[i]) idx = (int)i;
    if (idx >= 0) {
        *out = state->players[idx];
        used[idx] = true;
    } else {
        out->xuid = TV_PLACEHOLDER_XUID;
        out->virtual_ina = recomp_live_tv_placeholder_ina();
        snprintf(out->gamertag, sizeof out->gamertag, "%s", placeholder_name);
    }
}

/* Builds the ordered shadow roster: fighter0/host in slot 0, fighter1/player2
   (or non-local placeholder) in slot 1, local spectator in slot 2, and up to
   5 additional real players in slots 3..7. Guarantees online_get_local_player_slot() == -1.
   The viewer stays in the table as a retail spectator would: the type-1 join
   path (0x2a4cdb) seats every joiner and code such as 0x2949e0 assumes the
   local player is listed. recomp_live_tv_with_visible_roster hides it. */
static uint8_t build_shadow_roster(const RecompLiveTvState *state, const RecompLiveUser *local_user,
    RecompLiveTvPlayer out[RECOMP_LIVE_TV_MAX_PLAYERS])
{
    memset(out, 0, sizeof(RecompLiveTvPlayer) * RECOMP_LIVE_TV_MAX_PLAYERS);
    const uint8_t src_count = state != NULL && state->player_count <= RECOMP_LIVE_TV_MAX_PLAYERS
        ? state->player_count : 0u;
    const uint64_t local_xuid = local_user != NULL ? local_user->xuid : 0u;
    /* The host's state can still list the viewer just after they backed out
       of its lobby; the viewer must never take fighter slot 0 or 1. */
    bool used[RECOMP_LIVE_TV_MAX_PLAYERS] = {false};
    for (uint8_t i = 0u; i < src_count; ++i)
        used[i] = local_xuid != 0u && state->players[i].xuid == local_xuid;

    seat_fighter(&out[0], state, src_count, used, state != NULL ? state->fighter0_xuid : 0u, "HOST");
    out[0].flags |= 0x80u;
    seat_fighter(&out[1], state, src_count, used, state != NULL ? state->fighter1_xuid : 0u, "Waiting");
    out[1].flags &= (uint8_t)~0x80u;

    uint8_t count = 2u;
    if (local_xuid != 0u) {
        out[count].xuid = local_xuid;
        out[count].virtual_ina = local_user->address.virtual_ina;
        snprintf(out[count].gamertag, sizeof out[count].gamertag, "%s", local_user->gamertag);
        out[count].flags = 0u;
        ++count;
    }
    for (uint8_t i = 0u; i < src_count && count < RECOMP_LIVE_TV_MAX_PLAYERS; ++i) {
        if (used[i]) continue;
        out[count] = state->players[i];
        out[count].flags &= (uint8_t)~0x80u;
        ++count;
    }
    for (uint8_t i = 0u; i < count; ++i) {
        if (local_xuid == 0u || out[i].xuid != local_xuid)
            out[i].virtual_ina = shadow_slot_ina(i);
    }
    return count;
}

uint64_t recomp_live_tv_shadow_slot0_xuid(const RecompLiveTvState *state,
    const RecompLiveUser *local_user)
{
    RecompLiveTvPlayer roster[RECOMP_LIVE_TV_MAX_PLAYERS];
    build_shadow_roster(state, local_user, roster);
    return roster[0].xuid;
}

void recomp_live_tv_with_visible_roster(void (*body)(void))
{
    if (!recomp_live_tv_guest_ready()) {
        body();
        return;
    }
    uint32_t *count_slot = recomp_memory_u32(TV_SESSION_PLAYER_COUNT);
    const uint32_t count = *count_slot;
    uint8_t *players = recomp_memory(TV_SESSION_PLAYERS, RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES);
    uint8_t *records = recomp_memory(TV_SESSION_RECORDS, RECOMP_LIVE_TV_MAX_PLAYERS * 4u);
    uint32_t slot0_ina = 0u;
    memcpy(&slot0_ina, players, 4u);
    /* Only a shadow roster puts a 10.254.254.x address in slot 0. */
    if (count > RECOMP_LIVE_TV_MAX_PLAYERS || !recomp_live_tv_is_shadow_ina(slot0_ina)) {
        body();
        return;
    }
    uint64_t local_xuid = 0u;
    memcpy(&local_xuid, recomp_memory(TV_LOCAL_XUID, 8u), 8u);
    uint8_t saved_players[RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES];
    uint8_t saved_records[RECOMP_LIVE_TV_MAX_PLAYERS * 4u];
    memcpy(saved_players, players, sizeof saved_players);
    memcpy(saved_records, records, sizeof saved_records);

    /* Entries and their record pointers move together, so the list's per-slot
       queries (0x293b20, 0x293c30, 0x298cd0) still describe one player. */
    uint32_t orig_index[RECOMP_LIVE_TV_MAX_PLAYERS];
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint64_t xuid = 0u;
        memcpy(&xuid, saved_players + i * TV_SESSION_PLAYER_BYTES + 0x24u, 8u);
        if (xuid == TV_PLACEHOLDER_XUID || (local_xuid != 0u && xuid == local_xuid)) continue;
        memcpy(players + kept * TV_SESSION_PLAYER_BYTES, saved_players + i * TV_SESSION_PLAYER_BYTES,
            TV_SESSION_PLAYER_BYTES);
        memcpy(records + kept * 4u, saved_records + i * 4u, 4u);
        orig_index[kept] = i;
        ++kept;
    }
    uint8_t compact_players[RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES];
    uint8_t compact_records[RECOMP_LIVE_TV_MAX_PLAYERS * 4u];
    const size_t kept_player_bytes = (size_t)kept * TV_SESSION_PLAYER_BYTES;
    const size_t kept_record_bytes = (size_t)kept * 4u;
    if (kept != 0u) {
        memcpy(compact_players, players, kept_player_bytes);
        memcpy(compact_records, records, kept_record_bytes);
    }
    *count_slot = kept;
    body();
    /* A cleared roster (e.g. leave/teardown) must survive; any other unexpected
       count change restores the full snapshot rather than leaving a compacted table. */
    if (*count_slot == 0u && kept != 0u) return;
    if (*count_slot != kept) {
        memcpy(players, saved_players, sizeof saved_players);
        memcpy(records, saved_records, sizeof saved_records);
        *count_slot = count;
        return;
    }
    for (uint32_t j = 0u; j < kept; ++j) {
        if (memcmp(players + j * TV_SESSION_PLAYER_BYTES, compact_players + j * TV_SESSION_PLAYER_BYTES,
                TV_SESSION_PLAYER_BYTES) != 0)
            memcpy(saved_players + orig_index[j] * TV_SESSION_PLAYER_BYTES,
                players + j * TV_SESSION_PLAYER_BYTES, TV_SESSION_PLAYER_BYTES);
        if (memcmp(records + j * 4u, compact_records + j * 4u, 4u) != 0)
            memcpy(saved_records + orig_index[j] * 4u, records + j * 4u, 4u);
    }
    memcpy(players, saved_players, sizeof saved_players);
    memcpy(records, saved_records, sizeof saved_records);
    *count_slot = count;
}

void recomp_live_tv_write_roster_grades(const RecompLiveTvState *state)
{
    if (state == NULL || !recomp_live_tv_guest_ready()) return;
    uint32_t recent = *recomp_memory_u32(TV_RECENT_PLAYER_COUNT);
    if (recent > TV_RECENT_PLAYER_MAX) recent = TV_RECENT_PLAYER_MAX;
    for (uint32_t i = 0u; i < recent; ++i) {
        const uint8_t *entry = recomp_memory(TV_RECENT_PLAYERS + i * TV_RECENT_PLAYER_BYTES, TV_RECENT_PLAYER_BYTES);
        uint64_t xuid = 0u;
        uint32_t record = 0u;
        memcpy(&xuid, entry, 8u);
        memcpy(&record, entry + 0x38u, 4u);
        if (record == 0u) continue;
        for (uint8_t p = 0u; p < state->player_count && p < RECOMP_LIVE_TV_MAX_PLAYERS; ++p)
            if (state->players[p].xuid == xuid)
                *recomp_memory(record + TV_PROFILE_RECORD_GRADE, 1u) = state->players[p].grade;
    }
}

static void fill_settings_bytes(uint8_t dest[TV_SETTINGS_BYTES], const RecompLiveTvState *state)
{
    memset(dest, 0, TV_SETTINGS_BYTES);
    if (state != NULL && state->settings_size != 0u) {
        const size_t n = state->settings_size < TV_SETTINGS_BYTES ? state->settings_size : TV_SETTINGS_BYTES;
        memcpy(dest, state->settings, n);
    } else {
        static const char def_name[] = "DOA TV";
        for (unsigned i = 0u; def_name[i] != '\0'; ++i) dest[2u * i] = (uint8_t)def_name[i];
    }
    dest[0x20u] = 0u;
    dest[0x21u] = 0u;
}

size_t recomp_live_tv_build_type2(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user)
{
    RecompLiveTvPlayer roster[RECOMP_LIVE_TV_MAX_PLAYERS];
    const uint8_t count = build_shadow_roster(state, local_user, roster);
    const size_t total = 0x39u + (size_t)count * TV_SESSION_PLAYER_BYTES;
    if (out == NULL || capacity < total) return 0u;
    memset(out, 0, total);
    put16(out, (uint16_t)(total - 2u));
    out[2] = 2u;
    fill_settings_bytes(out + 3u, state);
    out[0x34u] = count;
    for (uint8_t i = 0u; i < count; ++i)
        fill_player_slot(out + 0x39u + (size_t)i * TV_SESSION_PLAYER_BYTES,
            roster[i].xuid, roster[i].virtual_ina, roster[i].gamertag, roster[i].flags, roster[i].grade);
    return total;
}

size_t recomp_live_tv_build_type10(uint8_t *out, size_t capacity, const RecompLiveTvState *state,
    const RecompLiveUser *local_user)
{
    RecompLiveTvPlayer roster[RECOMP_LIVE_TV_MAX_PLAYERS];
    const uint8_t count = build_shadow_roster(state, local_user, roster);
    const size_t total = 8u + (size_t)count * TV_SESSION_PLAYER_BYTES;
    if (out == NULL || capacity < total) return 0u;
    memset(out, 0, total);
    put16(out, (uint16_t)(total - 2u));
    out[2] = 10u;
    out[3] = count;
    for (uint8_t i = 0u; i < count; ++i)
        fill_player_slot(out + 8u + (size_t)i * TV_SESSION_PLAYER_BYTES,
            roster[i].xuid, roster[i].virtual_ina, roster[i].gamertag, roster[i].flags, roster[i].grade);
    return total;
}

size_t recomp_live_tv_build_type14(uint8_t *out, size_t capacity, const RecompLiveTvState *state)
{
    const size_t total = 3u + TV_SETTINGS_BYTES;
    if (out == NULL || capacity < total) return 0u;
    put16(out, (uint16_t)(TV_SETTINGS_BYTES + 1u));
    out[2] = 14u;
    fill_settings_bytes(out + 3u, state);
    return total;
}

size_t recomp_live_tv_build_msg08_role(uint8_t *out, size_t capacity, uint8_t subtype,
    uint64_t host_xuid, uint32_t match_role, uint32_t seq)
{
    if (out == NULL || capacity < 20u) return 0u;
    memset(out, 0, 20u);
    put16(out, 18u);
    out[2] = 8u;
    out[3] = subtype;
    put64le(out + 4u, host_xuid);
    put32(out + 12u, match_role);
    put32(out + 16u, seq);
    return 20u;
}

size_t recomp_live_tv_wrap_msg10(uint8_t *out, size_t capacity, const uint8_t *record,
    uint32_t record_size, uint64_t sender_xuid, bool force_first_flag)
{
    if (out == NULL || record == NULL || record_size < 0x18u || capacity < 3u + (size_t)record_size)
        return 0u;
    put16(out, (uint16_t)(record_size + 1u));
    out[2] = 16u;
    memcpy(out + 3u, record, record_size);
    if (sender_xuid != 0u) put64le(out + 3u, sender_xuid);
    if (force_first_flag) put32(out + 3u + 0x10u, get32(out + 3u + 0x10u) | 0x80000000u);
    return 3u + (size_t)record_size;
}

void recomp_live_tv_read_lobby_state(RecompLiveTvState *out)
{
    memset(out, 0, sizeof *out);
    if (!recomp_live_tv_guest_ready()) return;
    memcpy(out->kid, recomp_memory(TV_ONLINE_SESSION_KEY, 8u), 8u);
    const uint32_t role = *recomp_memory_u32(TV_MATCH_ROLE);
    if (role == TV_MATCH_ROLE_ACTIVE || role == TV_MATCH_ROLE_FIGHT || recomp_game_in_fight())
        out->flags |= RECOMP_LIVE_TV_FLAG_IN_FIGHT;

    uint32_t count = *recomp_memory_u32(TV_SESSION_PLAYER_COUNT);
    if (count > RECOMP_LIVE_TV_MAX_PLAYERS) count = RECOMP_LIVE_TV_MAX_PLAYERS;
    out->player_count = (uint8_t)count;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *slot = recomp_memory(TV_SESSION_PLAYERS + i * TV_SESSION_PLAYER_BYTES, TV_SESSION_PLAYER_BYTES);
        RecompLiveTvPlayer *dst = &out->players[i];
        memcpy(&dst->virtual_ina, slot + 0x00u, 4u);
        memcpy(&dst->xuid, slot + 0x24u, 8u);
        size_t len = 0u;
        while (len < 15u && slot[0x2cu + len] != 0u) {
            dst->gamertag[len] = (char)slot[0x2cu + len];
            ++len;
        }
        dst->gamertag[len] = '\0';
        dst->flags = slot[0x5cu];
        dst->grade = slot[0x5du];
    }
    if ((*recomp_memory(TV_LOCKSTEP_FLAGS, 1u) & 1u) != 0u) {
        memcpy(&out->fighter0_xuid, recomp_memory(TV_LOCKSTEP_P0, 8u), 8u);
        memcpy(&out->fighter1_xuid, recomp_memory(TV_LOCKSTEP_P1, 8u), 8u);
    } else if (count >= 2u) {
        out->fighter0_xuid = out->players[0].xuid;
        out->fighter1_xuid = out->players[1].xuid;
    }
    out->settings_size = TV_SETTINGS_BYTES;
    memcpy(out->settings, recomp_memory(TV_SETTINGS_RECORD, TV_SETTINGS_BYTES), TV_SETTINGS_BYTES);
}

uint16_t recomp_live_tv_build_msg10_header(uint8_t out[0x24], uint32_t *out_seq)
{
    if (!recomp_live_tv_guest_ready()) return 0u;
    const uint32_t seq = *recomp_memory_u32(TV_MATCH_SEQ);
    if (out_seq != NULL) *out_seq = seq;
    memset(out, 0, 0x24u);
    uint64_t local_xuid = 0u;
    memcpy(&local_xuid, recomp_memory(TV_LOCAL_XUID, 8u), 8u);
    put64le(out, local_xuid);
    put32(out + 8u, seq);
    const bool tag = *recomp_memory(TV_TAG_MODE, 1u) != 0u;
    const uint16_t rec_size = tag ? 0x21u : 0x1du;
    put32(out + 0x10u, tag ? 3u : 2u);
    put32(out + 0x14u, rec_size);
    if (!tag) {
        put32(out + 0x18u, *recomp_memory_u32(TV_HEADER_SINGLE_A));
        out[0x1cu] = *recomp_memory(TV_HEADER_SINGLE_B, 1u);
    } else {
        put32(out + 0x18u, *recomp_memory_u32(TV_HEADER_TAG_A));
        put32(out + 0x1cu, *recomp_memory_u32(TV_HEADER_TAG_B));
        out[0x20u] = *recomp_memory(TV_HEADER_TAG_C, 1u);
    }
    return rec_size;
}

uint16_t recomp_live_tv_build_msg10_end(uint8_t out[0x19])
{
    memset(out, 0, 0x19u);
    if (recomp_live_tv_guest_ready()) {
        uint64_t local_xuid = 0u;
        memcpy(&local_xuid, recomp_memory(TV_LOCAL_XUID, 8u), 8u);
        put64le(out, local_xuid);
        put32(out + 8u, *recomp_memory_u32(TV_MATCH_SEQ));
    }
    put32(out + 0x10u, 10u);
    put32(out + 0x14u, 0x19u);
    return 0x19u;
}

void recomp_live_tv_trigger_session_join(const RecompLiveSession *session, bool shadow)
{
    if (!recomp_live_tv_guest_ready() || session == NULL) return;
    uint8_t header[0x54];
    memset(header, 0, sizeof header);
    memcpy(header + 0x04u, session->id.kid, 8u);
    if (shadow) {
        fill_xnaddr(header + 0x0cu, recomp_live_tv_shadow_host_ina(), session->host.xuid);
    } else {
        fill_real_xnaddr(header + 0x0cu, &session->host.address);
    }
    memcpy(header + 0x30u, session->id.key, 16u);
    uint32_t pub_open = session->slots[1];
    if (shadow && pub_open == 0u) pub_open = 1u;
    memcpy(header + 0x40u, &pub_open, 4u);
    memcpy(header + 0x44u, &session->slots[3], 4u);
    memcpy(header + 0x48u, &session->slots[0], 4u);
    memcpy(header + 0x4cu, &session->slots[2], 4u);
    memcpy(recomp_memory(TV_SEARCH_RECORDS, sizeof header), header, sizeof header);
    uint8_t attrs[RECOMP_LIVE_ATTRIBUTES_BYTES];
    memset(attrs, 0, sizeof attrs);
    const uint32_t asize = session->attributes_size < sizeof attrs ? session->attributes_size : (uint32_t)sizeof attrs;
    if (asize != 0u) memcpy(attrs, session->attributes, asize);
    memcpy(recomp_memory(TV_SEARCH_RECORDS + 0x54u, sizeof attrs), attrs, sizeof attrs);
    *recomp_memory_u32(TV_SEARCH_COUNT) = 1u;

    const uint32_t args[2] = {0u, 0u};
    kernel_call_guest(TV_ONLINE_SESSION_JOIN, args, 2u);
}

void recomp_live_tv_enter_lobby_page(void)
{
    if (!recomp_live_tv_guest_ready()) return;
    if (*recomp_memory(TV_LIVE_PAGES + 0x98u, 1u) != 0u ||
        *recomp_memory(TV_LIVE_PAGES + 0x9au, 1u) != 0u)
        return;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    if (screen.live_page == TV_PAGE_SESSION_LOBBY) return;

    /* Exact transition sequence from live_search_results_update (0x2af610 case 10). */
    *recomp_memory_u32(TV_LIVE_PAGES + 0x84u) = TV_PAGE_SESSION_LOBBY;
    *recomp_memory_u32(TV_LIVE_PAGES + 0x88u) = 4u;
    *recomp_memory(TV_LIVE_PAGES + 0x98u, 1u) = 0x1eu;
    *recomp_memory(TV_LIVE_PAGES + 0x9au, 1u) = 1u;
    const int8_t depth = (int8_t)*recomp_memory(TV_LIVE_PAGES + 0x96u, 1u);
    if (depth >= 0) {
        const int32_t cur_page = (int32_t)*recomp_memory_u32(TV_LIVE_PAGES + (uint32_t)depth * 4u);
        if (cur_page >= 0 && cur_page < 0x1b && cur_page != 0x1c) {
            const uint32_t leave_fn = *recomp_memory_u32(TV_LIVE_PAGE_TABLE + (uint32_t)cur_page * 20u + 0x0cu);
            if (leave_fn != 0u) {
                const uint32_t arg[1] = {TV_LIVE_PAGES};
                kernel_call_guest(leave_fn, arg, 1u);
            }
        }
    }
}

void recomp_live_tv_leave_guest_session(void)
{
    if (!recomp_live_tv_guest_ready()) return;
    kernel_call_guest(TV_ONLINE_SESSION_LEAVE, NULL, 0u);
    kernel_call_guest(TV_CLEAR_MATCH_ROLE, NULL, 0u);
    *recomp_memory_u32(TV_MATCH_ROLE) = 0u;
    if (*recomp_memory_u32(TV_SESSION_PLAYER_COUNT) != 0u ||
        *recomp_memory_u32(TV_ONLINE_STATE) != 6u) {
        kernel_call_guest(TV_ONLINE_SESSION_TEARDOWN, NULL, 0u);
        *recomp_memory_u32(TV_ONLINE_STATE) = 6u;
    }
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    if (screen.live_page == TV_PAGE_SESSION_LOBBY) {
        /* Advance live_session_lobby_update (0x2b22f0) to case 4, which sees
           g_online_state == 6 on the next frame and exits cleanly to page 2. */
        *recomp_memory_u32(TV_LIVE_PAGES + 0x870u) = 4u;
    }
}
