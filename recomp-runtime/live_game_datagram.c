/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "live_transport.h"

#include <string.h>

#include "netplay_wire.h"

/* What the game may receive (live_transport.h)

   The game's receive loop (online_receive_datagrams, 0x2a4b90) trusts its
   peers as Xbox Live's signed consoles were trusted: no handler is told the
   datagram's length, counts and string lengths come from the datagram, and
   type 15 calls through a table indexed by it. So only datagrams shaped as the
   game's own senders build them reach it. Offsets are from the datagram's
   start; byte 2 is the type and the body starts at 3. */
enum {
    GAME_RECV_BYTES = 0x329,  /* the game's recvfrom buffer */
    GAME_PLAYERS = 8,         /* g_session_players' slots */
    GAME_PLAYER_BYTES = 0x5e, /* one slot: XNADDR, XUID, name, wide name */
    GAME_MSG0F_HANDLERS = 12, /* g_online_msg0f_handlers (0x7bfacc) */
};

/* A NUL within bytes [at, at + size): lstrcpyA copies until one. */
static bool game_text_ends(const uint8_t *datagram, size_t at, size_t size)
{
    return memchr(datagram + at, 0, size) != NULL;
}

/* A wide NUL within units [at, at + 2 * units): lstrcpyW copies until one. */
static bool game_wide_ends(const uint8_t *datagram, size_t at, size_t units)
{
    for (size_t i = 0u; i < units; ++i)
        if (datagram[at + 2u * i] == 0u && datagram[at + 2u * i + 1u] == 0u) return true;
    return false;
}

/* A player list: a count byte at count_at, then that many slots from
   players_at to the datagram's end. session_load_player_list copies count
   slots into the 8 of g_session_players, and recent_player_add copies each
   slot's names unbounded. */
static bool game_players_ok(const uint8_t *datagram, size_t size, size_t count_at, size_t players_at)
{
    if (size < players_at) return false;
    const size_t count = datagram[count_at];
    if (count > GAME_PLAYERS || size != players_at + count * GAME_PLAYER_BYTES) return false;
    for (size_t i = 0u; i < count; ++i) {
        const size_t slot = players_at + i * GAME_PLAYER_BYTES;
        if (!game_text_ends(datagram, slot + 0x2cu, 16u) || !game_wide_ends(datagram, slot + 0x3cu, 16u))
            return false;
    }
    return true;
}

/* A type-16 record's size by subtype, as online_msg10_record_size (0x294bb0)
   gives it to the sender. online_receive_msg10 (0x2999f0) never reads the
   length; it reads the subtype's fields, and 0x294c40 copies 4's and 5's
   whole, so a shorter record would be filled from the last datagram. */
static uint32_t game_msg10_record_bytes(uint32_t subtype)
{
    switch (subtype) {
    case 2u: return 0x1du;
    case 3u: return 0x21u;
    case 4u: return 0x170u;
    case 5u: return 0x19du;
    case 0u: case 1u: case 6u: case 7u: case 8u: case 9u: case 10u: return 0x19u;
    default: return 0x18u;
    }
}

bool recomp_live_game_datagram_ok(const uint8_t *datagram, size_t size)
{
    if (datagram == NULL || size < 3u || size > GAME_RECV_BYTES) return false;
    switch (datagram[2]) {
    case 0u: /* a join (online_session_join): name, wide name, XUID */
    case 1u:
        return size == 0x3cu && game_text_ends(datagram, 3u, 16u) && game_wide_ends(datagram, 0x13u, 16u);
    case 2u: /* the joined session: its settings record (type 14's), then the players */
        return size >= 0x39u && game_wide_ends(datagram, 3u, 17u) && game_players_ok(datagram, size, 0x34u, 0x39u);
    case 3u: case 5u: case 11u: case 17u: /* no body */
        return size == 3u;
    case 6u: /* a XUID */
        return size == 11u;
    case 7u: /* a count, then that many 10-byte records */
        return size >= 4u && size == 4u + datagram[3] * 10u;
    case 8u:
        return size == 20u;
    case 9u: { /* lockstep: id, batch, then batch_frames 20-byte pads */
        if (size < 0xfu + 20u || (size - 0xfu) % 20u != 0u || (size - 0xfu) / 20u > 4u) return false;
        /* The batch that starts lockstep carries the frames per batch and the
           delay, which online_lockstep_receive takes as they come and copies
           frames * 20 bytes into an 84-byte local. The host clamps them to
           1-4 and 2-7 (0x293a90, 0x293a60). */
        if (get32(datagram + 3u + 8u) != 0xffffffffu) return true;
        const uint8_t frames = datagram[3u + 0x10u], delay = datagram[3u + 0x11u];
        return frames >= 1u && frames <= 4u && delay >= 2u && delay <= 7u;
    }
    case 10u: /* the player list */
        return game_players_ok(datagram, size, 3u, 8u);
    case 12u: /* the session key, then the player list */
        return game_players_ok(datagram, size, 0x1bu, 0x20u);
    case 13u: /* a slot, which the game checks */
        return size == 4u;
    case 14u: /* the settings record: its wide name is lstrcpyW'd into 17 units */
        return size == 0x34u && game_wide_ends(datagram, 3u, 17u);
    case 15u: { /* a handler index, ..., the payload's length at 0x13, the payload */
        if (size < 0x15u) return false;
        const uint32_t handler = get32(datagram + 3u);
        const uint16_t payload = get16(datagram + 0x13u);
        if (handler >= GAME_MSG0F_HANDLERS || size != 0x15u + payload) return false;
        /* Character select: 0x130f90 and 0x130ef0 copy a 0x14-byte record
           without its length. The empty reply a sender makes before it has
           chosen (0x130d30, 0x130e10) would copy the last datagram's bytes
           whenever the id it names, which the peer sets, passes their check.
           The game asks again every second (0x133539) until it has a record;
           recomp_live_game_datagram_expected_drop tells these apart. */
        if (handler <= 3u) return payload == 0x14u;
        /* Match settings: controller settings, 0x42 bytes, then the stage's
           own state, which 0x268320 copies as payload - 0x54 bytes; the
           largest a stage sends is 0x1d (0x268d00). An empty one would make
           that copy 0xffac bytes. */
        if (handler == 4u) return payload >= 0x54u && payload <= 0x54u + 0x1du;
        /* Controller settings: 0xcffc0 reads a fixed 0x16 bytes, so the empty
           not-ready reply (0xd00b0) would apply stale ones. Asked again
           every second (0xd1874). */
        if (handler == 5u) return payload == 0x16u;
        /* Indexes 6-11 are the builders, which online_send_msg0f_request
           (0x2995f0) calls locally; its datagram carries 0-5. One received
           at an even index on slot 0 makes online_dispatch_msg0f (0x29da50)
           call the builder at index + 7, past the 12-entry table. */
        return false;
    }
    case 16u: { /* a record from byte 3: its subtype at 0x13, its own length at 0x17 */
        if (size < 3u + 0x18u) return false;
        const uint32_t record = get32(datagram + 0x17u);
        return record == size - 3u && record == game_msg10_record_bytes(get32(datagram + 0x13u) & 0x7fffffffu);
    }
    case 19u:
        return size == 0x78u;
    case 20u:
        return size == 200u;
    case 21u: /* a recent player's record: a name, a wide name */
        return size == 0x60u && game_text_ends(datagram, 0x0bu, 0x27u) && game_wide_ends(datagram, 0x32u, 16u);
    default: /* 4, 18 and above 21 have no handler */
        return false;
    }
}

bool recomp_live_game_datagram_expected_drop(const uint8_t *datagram, size_t size)
{
    if (datagram == NULL || size != 0x15u || datagram[2] != 15u || get16(datagram + 0x13u) != 0u) return false;
    const uint32_t handler = get32(datagram + 3u);
    return handler <= 3u || handler == 5u;
}
