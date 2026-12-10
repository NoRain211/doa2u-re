/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_client.h"

#include "ed25519.h"
#include "live_transport.h"
#include "live_tv_wire.h"
#include "matchmaker_wire.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* tools/matchmaker.py and docs/matchmaking.md: matchmaker_wire.h frames a
   packet as "D2MM", a version, a kind, this socket's nonce, then for a request
   the server's cookie, then a body whose numbers are big endian. An answer
   starts its body after the nonce. The transport owns the nonce, the cookie and
   the retry the server's COOKIE answer asks for, and fills those bytes in. */

enum {
    LIVE_DIGEST_BYTES = 64u,

    /* Request sizes. SESSION_PUT, SEARCH, STAT_WRITE and STAT_READ add their list. */
    LIVE_CHALLENGE_BYTES = MATCH_ASKED + 4u + 8u,
    LIVE_ED_CHALLENGE_BYTES = MATCH_ASKED + 4u + 8u + 8u, /* request, Ed25519 XUID, legacy HMAC XUID */
    LIVE_LOGON_BYTES = MATCH_ASKED + 4u + 8u + 32u + 64u + 4u + 4u + 8u + 1u + 15u,
    LIVE_LOGON_ANSWER = MATCH_ASKED + 4u + 8u, /* where a LOGON's 32-byte answer is */
    LIVE_NONCE_BYTES = 16u,                    /* the server's nonce, which that answer is made over */
    LIVE_ED_LOGON_BYTES = MATCH_ASKED + 4u + 8u + 32u + 64u + 64u + 4u + 4u + 8u + 1u + 15u,
    LIVE_ED_UPGRADE_BYTES = MATCH_ASKED + 4u + 8u + 32u + 64u + 32u + 64u + 4u + 4u + 8u + 1u + 15u,
    LIVE_ED_SIGNATURE = MATCH_ASKED + 4u + 8u + 32u, /* where an ED_LOGON or ED_UPGRADE's signature is */
    LIVE_ED_UPGRADE_HMAC = LIVE_ED_SIGNATURE + RECOMP_ED25519_SIGNATURE_BYTES,
    LIVE_ED_STATUS_NEW = 0u,
    LIVE_ED_STATUS_KNOWN = 1u,
    LIVE_ED_STATUS_UPGRADE = 2u,
    LIVE_HEARTBEAT_BYTES = MATCH_ASKED + 4u + 8u + 4u + 8u,
    LIVE_SESSION_PUT_BYTES = MATCH_ASKED + 4u + 8u + 16u + 2u,
    LIVE_SESSION_DEL_BYTES = MATCH_ASKED + 4u + 8u,
    LIVE_SEARCH_BYTES = MATCH_ASKED + 4u + 4u + 2u,
    LIVE_FIND_BYTES = MATCH_ASKED + 4u + 8u,
    LIVE_CONNECT_BYTES = MATCH_ASKED + 4u + 4u,
    LIVE_QUERY_BYTES = MATCH_ASKED + 4u, /* FRIENDS and MUTES */
    LIVE_FRIEND_OP_BYTES = MATCH_ASKED + 4u + 1u + 8u + 1u + 8u,
    LIVE_FEEDBACK_BYTES = MATCH_ASKED + 4u + 8u + 4u,
    LIVE_STAT_WRITE_BYTES = MATCH_ASKED + 4u + 4u + 8u + 1u,
    LIVE_STAT_ITEM_BYTES = 11u,
    LIVE_STAT_READ_BYTES = MATCH_ASKED + 4u + 4u + 1u,
    LIVE_LEADERS_BYTES = MATCH_ASKED + 4u + 4u + 8u + 4u + 1u,
    LIVE_MEMBERS_BYTES = MATCH_ASKED + 4u + 8u + 1u, /* then 8 bytes per XUID */
    LIVE_CHAT_BYTES = MATCH_ASKED + 4u + 8u + 1u,    /* then text bytes */
    LIVE_MAX_MEMBERS = 8u,                           /* g_session_players' slots */
    LIVE_LAN_ENDPOINT_BYTES = MATCH_ASKED + 4u + 4u + 2u,
    LIVE_TV_LIST_BYTES = MATCH_ASKED + 4u,
    LIVE_TV_WATCH_BYTES = MATCH_ASKED + 4u + 8u + 1u,
    LIVE_GROUP_BYTES = LIVE_FRIEND_OP_BYTES,

    /* Answer body sizes, after the header and nonce. */
    LIVE_CHALLENGED_BYTES = 4u + 1u + LIVE_NONCE_BYTES, /* a NONCE */
    LIVE_ED_NONCED_BYTES = 4u + 1u + 8u + LIVE_NONCE_BYTES + 32u + 64u, /* ED_NONCE: req, status, XUID, nonce, key, sig */
    LIVE_LOGGED_BYTES = 4u + 4u + 4u + 1u + 15u,
    LIVE_SESSION_OK_BYTES = 4u + 4u + 8u + 16u,
    LIVE_RESULT_BYTES = 4u + 4u + 1u + 1u,
    LIVE_RESULT_ROW_BYTES = 4u + 4u + 1u + 1u + 8u + 16u + 8u + 16u + 4u + 16u + 2u,
    LIVE_FRIEND_BYTES = 4u + 1u + 1u + 8u + 16u + 4u + 4u + 8u,
    LIVE_DONE_BYTES = 4u + 4u,
    LIVE_PUSH_BYTES = 1u + 8u + 8u,
    LIVE_CHAT_MSG_BYTES = 8u + 8u + 16u + 1u, /* kid, xuid, gamertag, length, then text */
    LIVE_MUTELIST_BYTES = 4u + 4u + 1u,
    LIVE_STATROW_BYTES = 4u + 4u + 1u + 1u + 4u + 8u + 16u + 4u + 1u,
    LIVE_STAT_BYTES = 11u, /* a stat in an answer: id, type, value */
    LIVE_LPEER_BYTES = 4u + 6u + 6u + 8u + 1u,
    LIVE_LPEER6_ENDPOINT = 1u + 16u + 2u, /* family (0, 4 or 6), address, port */
    LIVE_LPEER6_BYTES = 4u + 2u * LIVE_LPEER6_ENDPOINT + 8u + 1u,

    /* Timing. */
    LIVE_RETRY_MS = 500u,
    LIVE_TIMEOUT_MS = 5000u,
    LIVE_HEARTBEAT_MS = 5000u,
    /* An ED_CHALLENGE that has gone five sends unanswered is a matchmaker that
       predates it, which drops the kind; the HMAC logon goes for the rest of
       the 5 s window, unless a late ED_NONCE answers first. */
    LIVE_ED_FALLBACK_MS = 2500u,
    /* A CONNECT repeats this often while its LPEER is missing, for as long as
       the matchmaker keeps a repeated request's answer (60 s). */
    LIVE_CONNECT_MS = 1000u,
    LIVE_CONNECT_GIVE_UP_MS = 60000u,

    /* A full stat write (12 records) and a full stat read (12 board batches)
       may be in flight with the friends refresh, a leaderboard and the detached
       friend operations. Each pending request is resent every 500 ms, so all
       32 resend at 64 packets a second, which leaves the matchmaker's 100 a
       second room for first sends, heartbeats and CONNECTs. */
    LIVE_REQUEST_SLOTS = 32u,
    LIVE_CONNECT_SLOTS = 8u, /* one per peer slot in live_transport.c */
    LIVE_GROUP_CHILDREN = 8u,
    LIVE_REMEMBERED_INVITES = 8u,
    LIVE_ROWS_SEEN_BYTES = (RECOMP_LIVE_MAX_LEADER_ROWS + 7u) / 8u,
    LIVE_PORT = 1000u, /* the game's socket port, which the XNADDR carries */
    /* DOA2U's title id, the XBE certificate's at VA 0x10184 + 8, which the
       library copies into its context and XOnlineTitleIdIsSameTitle compares
       against. A friend row carries the title the friend logged on with. */
    LIVE_TITLE = 0x54430006u,
};

/* RANKINGS packing: a stat is 11 bytes on the wire (id u16, type u8, value
   i64), and a STATROW answer carries one row, as the game reads one record
   per row anyway. A group-7 write (61 stats) is 22 + 17 + 61 * 11 = 710 bytes
   and an answer row of 64 stats is 14 + 43 + 64 * 11 = 761, both inside the
   1,200-byte packet cap, so neither is split. */
_Static_assert(LIVE_STAT_WRITE_BYTES + RECOMP_LIVE_MAX_STAT_ATTRS * LIVE_STAT_ITEM_BYTES <= RECOMP_LIVE_PACKET_BYTES,
    "a full STAT_WRITE must fit one packet");
_Static_assert(MATCH_BODY + LIVE_STATROW_BYTES + RECOMP_LIVE_MAX_STAT_ATTRS * LIVE_STAT_BYTES <=
    RECOMP_LIVE_PACKET_BYTES, "a full STATROW must fit one packet");

/* What the client itself decides, as the HRESULT its poll reports. */
enum {
    LIVE_HRESULT_FAIL = 0x80004005u,
    LIVE_HRESULT_INVALIDARG = 0x80070057u,
    LIVE_HRESULT_ACCESSDENIED = 0x80070005u,
    LIVE_HRESULT_TIMEOUT = 0x800705B4u,
};

typedef struct LiveRequestState {
    uint32_t id;   /* the request id on the wire; 0 when the slot is free */
    uint8_t kind;  /* the kind that was sent */
    uint8_t op;    /* FRIEND_OP's op */
    int8_t status; /* RecompLiveStatus */
    uint32_t hresult;
    uint64_t sent_ms, last_ms; /* the 5 s window, and the last send */
    uint16_t size;
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    uint32_t total, count; /* rows the answer holds, and those that arrived */
    uint8_t seen[LIVE_ROWS_SEEN_BYTES];
    uint32_t board_total;
    uint32_t virtual_ina;
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    RecompLiveSessionId session;
    /* A group request (a game invite to several friends) and its children. */
    uint32_t head; /* 0 outside a group, else the head slot's index plus one */
    uint32_t subs[LIVE_GROUP_CHILDREN]; /* the head's own id first, then its children */
    uint32_t sub_count;
    bool own_done;
    uint32_t own_hresult;
    uint64_t xuid; /* FRIEND_OP's target, also an accepted invite's sender */
    uint8_t kid[8];
    uint8_t answer;
    bool owned;   /* the client started it (a push), so the client frees it too */
    bool relogon; /* fresh logon started after a refused HEARTBEAT: timing out signs out */
    uint8_t server_key[RECOMP_LIVE_ED_KEY_BYTES]; /* the key an ED_NONCE for this logon was signed with */
    union {
        RecompLiveSession sessions[RECOMP_LIVE_MAX_RESULTS];
        RecompLiveTvRow tv_rows[RECOMP_LIVE_MAX_RESULTS];
        RecompLiveTvStatus tv_status;
        RecompLiveFriend friends[RECOMP_LIVE_MAX_FRIENDS];
        uint64_t mutes[RECOMP_LIVE_MAX_MUTES];
        RecompLiveLeaderRow rows[RECOMP_LIVE_MAX_LEADER_ROWS];
    } answer_at;
} LiveRequestState;

/* A CONNECT this side sent for one peer, kept so the pairing's LPEER can stop
   its repeats and so an introduction this side did not ask for is answered
   once, not on every repeat. */
typedef struct LiveConnect {
    uint32_t virtual_ina; /* 0 when the slot is free */
    bool repeating;       /* the peer's LPEER has not come yet */
    uint64_t last_ms;     /* the last send */
    uint64_t until_ms;    /* the repeats stop here, outlasting a lost packet */
    uint8_t token[8];     /* the pairing its last LPEER named */
    uint16_t size;
    uint8_t packet[LIVE_CONNECT_BYTES];
} LiveConnect;

typedef struct LiveClient {
    RecompLiveBackend backend;
    bool attached;
    RecompLiveIdentity identity;
    char server[256]; /* the matchmaker as "host:port" in lowercase, which the identity's list names it by */
    bool server_known; /* logged on there in this run, whatever came of writing the list */
    /* Logs on with the HMAC account: the identity has no Ed25519 key, or this
       matchmaker never answered an ED_CHALLENGE. */
    bool legacy;
    /* The matchmaker's pinned key: pin is 1 when server_key holds it, 0 when
       none is pinned yet, -1 when the list could not be read. */
    int pin;
    uint8_t server_key[RECOMP_LIVE_ED_KEY_BYTES];
    bool key_refused; /* an answer under another key was reported */
    char digest[LIVE_DIGEST_BYTES];
    RecompLiveUser user;
    bool logged_on;
    uint32_t virtual_ina;
    uint64_t now_ms;
    uint64_t heartbeat_ms;
    bool heartbeat_due;
    uint32_t presence;
    uint8_t presence_kid[8];
    /* The game's session players, which a host reports in MEMBERS. */
    uint64_t members[LIVE_MAX_MEMBERS];
    uint32_t member_count;
    uint8_t members_kid[8];
    bool members_due;
    bool lan_due;  /* a logon's LAN_ENDPOINT, before the first heartbeat repeats it */
    bool lan_sent; /* a non-zero LAN_ENDPOINT was reported, so losing it clears it with zero */
    LiveRequestState requests[LIVE_REQUEST_SLOTS];
    uint32_t next_id;
    /* The pairings this side asked for and whose LPEER has not come. */
    LiveConnect connects[LIVE_CONNECT_SLOTS];
    /* The latest friend list, which friends() hands out. */
    RecompLiveFriend friends[RECOMP_LIVE_MAX_FRIENDS];
    uint32_t friend_count;
    /* The invite this player accepted, which accepted_invite() hands out. */
    RecompLiveFriend accepted;
    bool has_accepted;
    /* The latest mute list, which mutes() hands out. */
    uint64_t mutes[RECOMP_LIVE_MAX_MUTES];
    uint32_t mute_count;
    /* Invites pushed to this player, so answer_invite knows the kid. */
    struct { uint64_t xuid; uint8_t kid[8]; } invites[LIVE_REMEMBERED_INVITES];
    uint32_t invite_count;
    /* FRIENDS requests in flight, so a push while one is out asks nothing more. */
    uint32_t friends_asking_count;
    /* DOA TV push callbacks (live_tv.c). */
    RecompLiveTvCallbacks tv_callbacks;
} LiveClient;

/* One player per process: Live runs with the game, not beside it. */
static LiveClient live;
static RecompLiveChatHandler live_chat_handler;

/* A gamertag field: the ASCII before its first zero, at most max and 15 bytes. */
static void copy_tag_n(char out[RECOMP_LIVE_GAMERTAG_BYTES], const uint8_t *field, size_t max)
{
    match_copy_tag_n(out, RECOMP_LIVE_GAMERTAG_BYTES, field, max);
}

static void copy_tag(char out[RECOMP_LIVE_GAMERTAG_BYTES], const uint8_t *field)
{
    copy_tag_n(out, field, RECOMP_LIVE_GAMERTAG_BYTES - 1u);
}

/* A clock that went backwards (a test's, or the host's) is no time at all, not 2^64 ms. */
static uint64_t elapsed_ms(uint64_t now, uint64_t since)
{
    return now >= since ? now - since : 0u;
}

static uint32_t next_request_id(void)
{
    do {
        ++live.next_id;
    } while (live.next_id == 0u);
    return live.next_id;
}

static void mac_of_xuid(uint64_t xuid, uint8_t mac[6])
{
    mac[0] = 0x00u;
    mac[1] = 0x50u;
    mac[2] = 0xF2u;
    mac[3] = (uint8_t)xuid;
    mac[4] = (uint8_t)(xuid >> 8);
    mac[5] = (uint8_t)(xuid >> 16);
}

/* The 00:50:F2 MAC plus the low three bytes of the HMAC XUID, whichever XUID
   logs on: the game encrypts ups.dat under the XNADDR's MAC (0x21280), so a
   new MAC loses every profile. 0.7.2 took the Ed25519 XUID's; former_mac
   keeps that one for the profiles it saved. */
static void fill_address(RecompLiveUser *user)
{
    user->address.virtual_ina = live.virtual_ina;
    user->address.port = LIVE_PORT;
    mac_of_xuid(live.identity.xuid, user->address.mac);
    memset(user->former_mac, 0, sizeof user->former_mac);
    if (live.identity.ed_xuid != 0u) mac_of_xuid(live.identity.ed_xuid, user->former_mac);
}

static void send_packet(const uint8_t *packet, size_t size)
{
    recomp_live_transport_send_server(packet, size);
}

/* Starts a request packet and returns where its body goes, or NULL when it does not fit. */
static uint8_t *begin_request(uint8_t kind, uint32_t id, uint8_t *packet, size_t capacity, size_t size)
{
    static const uint8_t zero_token[RECOMP_NETPLAY_TOKEN_BYTES] = {0u};
    if (packet == NULL || capacity < size) return NULL;
    /* The nonce and the cookie are the transport's: it writes them when this
       packet goes out, and writes them again on a resend. */
    uint8_t *at = match_header(packet, kind, zero_token, zero_token);
    put32be(at, id);
    memset(at + 4u, 0, size - MATCH_ASKED - 4u);
    return at + 4u;
}

/* Clears a slot but for its rows: readers bound them by count, and each
   handler zeroes a row before it fills it. */
static void clear_request(LiveRequestState *slot)
{
    memset(slot, 0, offsetof(LiveRequestState, answer_at));
}

static LiveRequestState *new_request(uint8_t kind, uint32_t *id)
{
    for (uint32_t i = 0u; i < LIVE_REQUEST_SLOTS; ++i) {
        LiveRequestState *slot = &live.requests[i];
        if (slot->id != 0u) continue;
        clear_request(slot);
        slot->id = next_request_id();
        slot->kind = kind;
        slot->status = RECOMP_LIVE_PENDING;
        *id = slot->id;
        return slot;
    }
    *id = 0u;
    return NULL;
}

static LiveRequestState *find_request(uint32_t id)
{
    if (id == 0u) return NULL;
    for (uint32_t i = 0u; i < LIVE_REQUEST_SLOTS; ++i)
        if (live.requests[i].id == id) return &live.requests[i];
    return NULL;
}

static LiveRequestState *slot_at(uint32_t index)
{
    return index < LIVE_REQUEST_SLOTS ? &live.requests[index] : NULL;
}

static uint32_t slot_index(const LiveRequestState *slot)
{
    return (uint32_t)(slot - live.requests);
}

/* A FRIENDS request stops counting once, whether it ends or is released first. */
static void friends_ask_ended(const LiveRequestState *slot)
{
    if (slot->kind == LIVE_FRIENDS && slot->status == RECOMP_LIVE_PENDING && live.friends_asking_count != 0u)
        --live.friends_asking_count;
}

/* Every terminal transition of a request ends here, so a FRIENDS request is
   uncounted whichever way it ends: an answer, a refusal or a timeout. */
static void finish_request(LiveRequestState *slot, uint32_t hresult)
{
    friends_ask_ended(slot);
    slot->status = hresult == 0u ? RECOMP_LIVE_DONE : RECOMP_LIVE_FAILED;
    slot->hresult = hresult;
}

/* A request the client started for itself (a push's friend list) has no guest
   caller to release it: free the slot once its result is stored. */
static void drop_owned(LiveRequestState *slot)
{
    if (slot == NULL || !slot->owned || slot->status == RECOMP_LIVE_PENDING) return;
    clear_request(slot);
}

/* Sends a built request, keeping it for the resends inside the 5 s window. */
static bool send_request(LiveRequestState *slot, const uint8_t *packet, size_t size)
{
    if (slot == NULL || size > sizeof slot->packet) return false;
    memcpy(slot->packet, packet, size);
    slot->size = (uint16_t)size;
    slot->sent_ms = slot->last_ms = live.now_ms;
    send_packet(slot->packet, size);
    return true;
}

/* A slot for a request of this kind, and its packet begun for the body to fill
   in at *at; NULL, with the slot given back, when none is free or the packet
   does not fit. */
static LiveRequestState *start_request(uint8_t kind, uint8_t *packet, size_t capacity, size_t size, uint8_t **at)
{
    uint32_t id;
    LiveRequestState *slot = new_request(kind, &id);
    if (slot == NULL) return NULL;
    *at = begin_request(kind, id, packet, capacity, size);
    if (*at == NULL) {
        slot->id = 0u;
        return NULL;
    }
    return slot;
}

/* Sends what start_request began and returns its id, or 0 with the slot given back. */
static uint32_t send_started(LiveRequestState *slot, const uint8_t *packet, size_t size)
{
    const uint32_t id = slot->id;
    if (!send_request(slot, packet, size)) {
        slot->id = 0u;
        return 0u;
    }
    if (slot->kind == LIVE_FRIENDS) ++live.friends_asking_count;
    return id;
}

/* The pairing this side sent a CONNECT for, and whether its LPEER is missing. */
static LiveConnect *connect_find(uint32_t virtual_ina)
{
    for (uint32_t i = 0u; i < LIVE_CONNECT_SLOTS; ++i)
        if (live.connects[i].virtual_ina == virtual_ina) return &live.connects[i];
    return NULL;
}

/* A slot for one pairing, the least recently used when every one is held. */
static LiveConnect *connect_claim(uint32_t virtual_ina)
{
    LiveConnect *oldest = &live.connects[0];
    for (uint32_t i = 0u; i < LIVE_CONNECT_SLOTS; ++i) {
        LiveConnect *slot = &live.connects[i];
        if (slot->virtual_ina == 0u) {
            memset(slot, 0, sizeof *slot);
            slot->virtual_ina = virtual_ina;
            return slot;
        }
        if (slot->last_ms < oldest->last_ms) oldest = slot;
    }
    memset(oldest, 0, sizeof *oldest);
    oldest->virtual_ina = virtual_ina;
    return oldest;
}

/* CONNECT names the player to pair with, under the request id its repeats keep. */
static bool build_connect(uint8_t *packet, size_t capacity, uint32_t id, uint32_t virtual_ina)
{
    uint8_t *at = begin_request(LIVE_CONNECT, id, packet, capacity, LIVE_CONNECT_BYTES);
    if (at == NULL) return false;
    memcpy(at, &virtual_ina, 4u); /* network order, as the wire carries it */
    return true;
}

/* Asks the matchmaker to pair this player with another, and keeps the ask so it
   can repeat with the same request id until the other player is heard: its
   repeats also re-send the other side's LPEER, which may be the one lost. A
   joiner asks when its first datagram needs a route, and again when the
   transport hears nothing back; a host asks after the joiner's LPEER, which is
   how the matchmaker comes to grant each side the other's stats. An ask still
   repeating is left alone, so LPEERs never start a ping-pong of CONNECTs. */
static void ask_connect(uint32_t virtual_ina)
{
    uint8_t packet[LIVE_CONNECT_BYTES];
    if (!live.logged_on || virtual_ina == 0u) return;
    LiveConnect *ask = connect_find(virtual_ina);
    if (ask != NULL && ask->repeating) return;
    if (ask == NULL) ask = connect_claim(virtual_ina);
    if (ask == NULL) return;
    const uint32_t id = next_request_id();
    if (!build_connect(packet, sizeof packet, id, virtual_ina)) {
        ask->virtual_ina = 0u;
        return;
    }
    memcpy(ask->packet, packet, sizeof packet);
    ask->size = LIVE_CONNECT_BYTES;
    ask->last_ms = live.now_ms;
    ask->until_ms = live.now_ms + LIVE_CONNECT_GIVE_UP_MS;
    ask->repeating = true;
    send_packet(ask->packet, ask->size);
}

/* A group request is done when its own invite and each child have answered. */
static void settle_group(uint32_t head_index)
{
    LiveRequestState *head = slot_at(head_index);
    if (head == NULL || head->id == 0u || head->sub_count == 0u) return;
    uint32_t failed = 0u, hresult = 0u;
    for (uint32_t i = 0u; i < head->sub_count; ++i) {
        const uint32_t id = head->subs[i];
        if (id == head->id) {
            if (!head->own_done) return;
            if (head->own_hresult != 0u) {
                ++failed;
                hresult = head->own_hresult;
            }
            continue;
        }
        LiveRequestState *child = find_request(id);
        if (child == NULL || child->status == RECOMP_LIVE_PENDING) return;
        if (child->status == RECOMP_LIVE_FAILED) {
            ++failed;
            if (hresult == 0u) hresult = child->hresult;
        }
    }
    if (failed == 0u) {
        finish_request(head, 0u);
        return;
    }
    finish_request(head, hresult != 0u ? hresult : LIVE_HRESULT_FAIL);
}

static bool mark_row(LiveRequestState *slot, uint32_t index)
{
    if (index >= RECOMP_LIVE_MAX_LEADER_ROWS || index >= slot->total) return false;
    const uint8_t bit = (uint8_t)(1u << (index & 7u));
    if (slot->seen[index >> 3] & bit) return false;
    slot->seen[index >> 3] |= bit;
    ++slot->count;
    return true;
}

static void remember_invite(uint64_t xuid, const uint8_t kid[8])
{
    for (uint32_t i = 0u; i < live.invite_count; ++i) {
        if (live.invites[i].xuid != xuid) continue;
        memcpy(live.invites[i].kid, kid, 8u);
        return;
    }
    if (live.invite_count == LIVE_REMEMBERED_INVITES) {
        memmove(&live.invites[0], &live.invites[1], sizeof live.invites[0] * (LIVE_REMEMBERED_INVITES - 1u));
        --live.invite_count;
    }
    live.invites[live.invite_count].xuid = xuid;
    memcpy(live.invites[live.invite_count].kid, kid, 8u);
    ++live.invite_count;
}

static const uint8_t *remembered_invite(uint64_t xuid)
{
    for (uint32_t i = 0u; i < live.invite_count; ++i)
        if (live.invites[i].xuid == xuid) return live.invites[i].kid;
    return NULL;
}

static size_t tag_length(const char *tag)
{
    size_t length = 0u;
    while (tag[length] != '\0' && length < RECOMP_LIVE_GAMERTAG_BYTES - 1u) ++length;
    return length;
}

/* A logon is two requests under one id: ED_CHALLENGE asks the matchmaker for
   a signed nonce, and ED_LOGON answers it (CHALLENGE and LOGON for the HMAC
   account). The slot holds whichever is out, so each goes again every 500 ms
   until its answer comes. A logon the client starts itself (owned), the HMAC
   account's heartbeat or a fresh logon a refused HEARTBEAT asks for, is one
   the game never polls. */
static uint32_t start_logon(bool owned)
{
    uint8_t packet[LIVE_ED_CHALLENGE_BYTES];
    uint32_t id;
    LiveRequestState *slot = new_request(LIVE_LOGON, &id);
    const uint8_t kind = live.legacy ? LIVE_CHALLENGE : LIVE_ED_CHALLENGE;
    const size_t size = live.legacy ? LIVE_CHALLENGE_BYTES : LIVE_ED_CHALLENGE_BYTES;
    uint8_t *at = slot != NULL ? begin_request(kind, id, packet, sizeof packet, size) : NULL;
    if (at == NULL) {
        if (slot != NULL) slot->id = 0u;
        return 0u;
    }
    if (live.legacy) {
        put64be(at, live.identity.xuid);
    } else {
        put64be(at, live.identity.ed_xuid);
        put64be(at + 8u, live.identity.xuid);
    }
    slot->owned = owned;
    if (!send_request(slot, packet, size)) {
        slot->id = 0u;
        return 0u;
    }
    return id;
}

/* The 96-byte metadata tail shared by LOGON, ED_LOGON and ED_UPGRADE:
   digest (64), title (4), presence (4), presence_kid (8), tag_len (1), tag (15). */
static void write_logon_tail(uint8_t *tail)
{
    const size_t length = tag_length(live.user.gamertag);
    memcpy(tail, live.digest, sizeof live.digest);
    put32be(tail + 64u, LIVE_TITLE);
    put32be(tail + 68u, live.presence);
    memcpy(tail + 72u, live.presence_kid, 8u);
    tail[80] = (uint8_t)length;
    memcpy(tail + 81u, live.user.gamertag, length);
}

/* Packs the authenticated logon transcript: nonce, optional server_key, kind,
   then packet[MATCH_ASKED..skip_start) and packet[skip_end..size). */
static size_t pack_auth_transcript(uint8_t *out, const uint8_t nonce[LIVE_NONCE_BYTES],
    const uint8_t *server_key, uint8_t kind, const uint8_t *packet, size_t size,
    size_t skip_start, size_t skip_end)
{
    size_t at = 0u;
    memcpy(out + at, nonce, LIVE_NONCE_BYTES);
    at += LIVE_NONCE_BYTES;
    if (server_key != NULL) {
        memcpy(out + at, server_key, RECOMP_LIVE_ED_KEY_BYTES);
        at += RECOMP_LIVE_ED_KEY_BYTES;
    }
    out[at++] = kind;
    const size_t head = skip_start - MATCH_ASKED;
    memcpy(out + at, packet + MATCH_ASKED, head);
    at += head;
    const size_t tail = size - skip_end;
    memcpy(out + at, packet + skip_end, tail);
    return at + tail;
}

/* The LOGON that answers a NONCE. An XUID the matchmaker has no account for
   registers with its proof, the one LOGON that carries it. Any other carries
   an HMAC, under the account's key, of the nonce, the kind and every field but
   the answer itself, which nobody can use for another logon. */
static bool build_logon(uint8_t packet[LIVE_LOGON_BYTES], uint32_t id, bool registered,
    const uint8_t nonce[LIVE_NONCE_BYTES])
{
    enum { ANSWERED = LIVE_LOGON_ANSWER + RECOMP_LIVE_HMAC_BYTES };
    uint8_t message[LIVE_NONCE_BYTES + 1u + LIVE_LOGON_BYTES - MATCH_ASKED - RECOMP_LIVE_HMAC_BYTES];
    uint8_t *at = begin_request(LIVE_LOGON, id, packet, LIVE_LOGON_BYTES, LIVE_LOGON_BYTES);
    if (at == NULL) return false;
    put64be(at, live.identity.xuid);
    write_logon_tail(packet + ANSWERED);
    if (!registered) {
        memcpy(packet + LIVE_LOGON_ANSWER, live.identity.proof, RECOMP_LIVE_IDENTITY_PROOF_BYTES);
        return true;
    }
    const size_t size = pack_auth_transcript(message, nonce, NULL, LIVE_LOGON, packet, LIVE_LOGON_BYTES,
        LIVE_LOGON_ANSWER, ANSWERED);
    return recomp_live_hmac(live.identity.key, message, size, packet + LIVE_LOGON_ANSWER);
}

/* The ED_LOGON that answers an ED_NONCE: the account's public key and its
   signature of the nonce, the kind and every other field, which nobody can use
   for another logon. Registering sends nothing more, so a matchmaker that lost
   its accounts is simply registered with again. */
static bool build_ed_logon(uint8_t packet[LIVE_ED_LOGON_BYTES], uint32_t id, uint64_t xuid,
    const uint8_t nonce[LIVE_NONCE_BYTES])
{
    enum { SIGNED = LIVE_ED_SIGNATURE + RECOMP_ED25519_SIGNATURE_BYTES };
    uint8_t message[LIVE_NONCE_BYTES + 1u + LIVE_ED_LOGON_BYTES - MATCH_ASKED - RECOMP_ED25519_SIGNATURE_BYTES];
    uint8_t *at = begin_request(LIVE_ED_LOGON, id, packet, LIVE_ED_LOGON_BYTES, LIVE_ED_LOGON_BYTES);
    if (at == NULL) return false;
    put64be(at, xuid);
    memcpy(at + 8u, live.identity.ed_key, RECOMP_ED25519_KEY_BYTES);
    write_logon_tail(packet + SIGNED);
    const size_t size = pack_auth_transcript(message, nonce, NULL, LIVE_ED_LOGON, packet, LIVE_ED_LOGON_BYTES,
        LIVE_ED_SIGNATURE, SIGNED);
    recomp_ed25519_sign(live.identity.ed_seed, message, size, packet + LIVE_ED_SIGNATURE);
    return true;
}

/* The ED_UPGRADE that converts an existing HMAC account in place to Ed25519,
   keeping its XUID, friends and stats: an HMAC under the old key bound to this
   server, nonce, kind and new public key (never sending the proof), then an
   Ed25519 signature over everything including that HMAC. */
static bool build_ed_upgrade(uint8_t packet[LIVE_ED_UPGRADE_BYTES], uint32_t id, uint64_t xuid,
    const uint8_t nonce[LIVE_NONCE_BYTES], const uint8_t server_key[RECOMP_LIVE_ED_KEY_BYTES])
{
    enum {
        HMAC_END = LIVE_ED_UPGRADE_HMAC + RECOMP_LIVE_HMAC_BYTES,
        HMAC_MSG_BYTES = LIVE_NONCE_BYTES + RECOMP_LIVE_ED_KEY_BYTES + 1u +
            (LIVE_ED_SIGNATURE - MATCH_ASKED) + (LIVE_ED_UPGRADE_BYTES - HMAC_END),
        SIG_MSG_BYTES = HMAC_MSG_BYTES + RECOMP_LIVE_HMAC_BYTES,
    };
    _Static_assert((size_t)HMAC_MSG_BYTES <= (size_t)RECOMP_LIVE_HMAC_MESSAGE_BYTES, "ED_UPGRADE HMAC message must fit");
    uint8_t message[SIG_MSG_BYTES];
    uint8_t *at = begin_request(LIVE_ED_UPGRADE, id, packet, LIVE_ED_UPGRADE_BYTES, LIVE_ED_UPGRADE_BYTES);
    if (at == NULL) return false;
    put64be(at, xuid);
    memcpy(at + 8u, live.identity.ed_key, RECOMP_ED25519_KEY_BYTES);
    write_logon_tail(packet + HMAC_END);
    const size_t hmac_size = pack_auth_transcript(message, nonce, server_key, LIVE_ED_UPGRADE, packet,
        LIVE_ED_UPGRADE_BYTES, LIVE_ED_SIGNATURE, HMAC_END);
    if (!recomp_live_hmac(live.identity.key, message, hmac_size, packet + LIVE_ED_UPGRADE_HMAC)) return false;
    const size_t sig_size = pack_auth_transcript(message, nonce, server_key, LIVE_ED_UPGRADE, packet,
        LIVE_ED_UPGRADE_BYTES, LIVE_ED_SIGNATURE, LIVE_ED_UPGRADE_HMAC);
    recomp_ed25519_sign(live.identity.ed_seed, message, sig_size, packet + LIVE_ED_SIGNATURE);
    return true;
}

/* MEMBERS is not a request the guest waits on: it goes on a change and with
   every heartbeat, so a lost one is said again within 5 s, and nothing answers
   it. Only the session's host is listened to. */
static void send_members(void)
{
    uint8_t packet[LIVE_MEMBERS_BYTES + LIVE_MAX_MEMBERS * 8u];
    const size_t size = LIVE_MEMBERS_BYTES + live.member_count * 8u;
    uint8_t *at = begin_request(LIVE_MEMBERS, next_request_id(), packet, sizeof packet, size);
    if (at == NULL) return;
    memcpy(at, live.members_kid, 8u);
    at[8] = (uint8_t)live.member_count;
    for (uint32_t i = 0u; i < live.member_count; ++i) put64be(at + 9u + 8u * i, live.members[i]);
    send_packet(packet, size);
    live.members_due = false;
}

/* LAN_ENDPOINT goes after a logon and with every heartbeat, as MEMBERS does,
   so a lost one or a new local address is said within 5 s. The matchmaker
   tells it only to players behind the same public address. */
static void send_lan_endpoint(void)
{
    live.lan_due = false;
    uint32_t address = 0u;
    uint16_t port = 0u;
    const bool known = recomp_live_transport_local_endpoint(&address, &port);
    if (!known && !live.lan_sent) return;
    uint8_t packet[LIVE_LAN_ENDPOINT_BYTES];
    uint8_t *at = begin_request(LIVE_LAN_ENDPOINT, next_request_id(), packet, sizeof packet, sizeof packet);
    if (at == NULL) return;
    memcpy(at, &address, 4u); /* both already in network order; zeros clear a stale endpoint */
    memcpy(at + 4u, &port, 2u);
    send_packet(packet, sizeof packet);
    if (known) live.lan_sent = true; /* keep repeating zero on heartbeats so a lost clear still lands */
}

/* An Ed25519 account's heartbeat is one HEARTBEAT, which the matchmaker takes
   only from the socket that logged the account on, so it needs no signature.
   The HMAC account's is a whole logon, so no LOGON goes out that the
   matchmaker did not just ask for. With no slot free, the next tick tries again. */
static void send_heartbeat(void)
{
    if (live.legacy) {
        if (start_logon(true) == 0u) return;
    } else {
        uint8_t packet[LIVE_HEARTBEAT_BYTES];
        uint8_t *at;
        LiveRequestState *slot = start_request(LIVE_HEARTBEAT, packet, sizeof packet, sizeof packet, &at);
        if (slot == NULL) return;
        put64be(at, live.user.xuid);
        put32be(at + 8u, live.presence);
        memcpy(at + 12u, live.presence_kid, 8u);
        slot->owned = true;
        if (send_started(slot, packet, sizeof packet) == 0u) return;
    }
    live.heartbeat_ms = live.now_ms;
    live.heartbeat_due = false;
}

static uint32_t build_session_put(uint8_t *packet, size_t capacity, const uint8_t kid[8],
    const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS], const uint8_t *attributes, uint32_t attributes_size)
{
    if (attributes_size > RECOMP_LIVE_ATTRIBUTES_BYTES) return 0u;
    if (attributes_size != 0u && attributes == NULL) return 0u;
    const size_t size = LIVE_SESSION_PUT_BYTES + attributes_size;
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_SESSION_PUT, packet, capacity, size, &at);
    if (slot == NULL) return 0u;
    memcpy(at, kid, 8u);
    for (unsigned i = 0u; i < RECOMP_LIVE_SESSION_SLOTS; ++i) put32be(at + 8u + 4u * i, slots[i]);
    put16be(at + 24u, (uint16_t)attributes_size);
    if (attributes_size != 0u) memcpy(at + 26u, attributes, attributes_size);
    return send_started(slot, packet, size);
}

static uint32_t build_session_del(uint8_t *packet, size_t capacity, const uint8_t kid[8])
{
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_SESSION_DEL, packet, capacity, LIVE_SESSION_DEL_BYTES, &at);
    if (slot == NULL) return 0u;
    memcpy(at, kid, 8u);
    return send_started(slot, packet, LIVE_SESSION_DEL_BYTES);
}

static uint32_t build_search(uint8_t *packet, size_t capacity, uint32_t procedure, const uint8_t *filters,
    uint32_t filters_size)
{
    if (filters_size > RECOMP_LIVE_PACKET_BYTES - LIVE_SEARCH_BYTES) return 0u;
    const size_t size = LIVE_SEARCH_BYTES + filters_size;
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_SEARCH, packet, capacity, size, &at);
    if (slot == NULL) return 0u;
    put32be(at, procedure);
    put16be(at + 4u, (uint16_t)filters_size);
    if (filters_size != 0u) memcpy(at + 6u, filters, filters_size);
    return send_started(slot, packet, size);
}

static uint32_t build_find(uint8_t *packet, size_t capacity, const uint8_t kid[8])
{
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_FIND, packet, capacity, LIVE_FIND_BYTES, &at);
    if (slot == NULL) return 0u;
    memcpy(at, kid, 8u);
    return send_started(slot, packet, LIVE_FIND_BYTES);
}

static uint32_t build_query(uint8_t kind, uint8_t *packet, size_t capacity)
{
    uint8_t *at;
    LiveRequestState *slot = start_request(kind, packet, capacity, LIVE_QUERY_BYTES, &at);
    if (slot == NULL) return 0u;
    return send_started(slot, packet, LIVE_QUERY_BYTES);
}

static uint32_t build_friend_op(uint8_t *packet, size_t capacity, uint8_t op, uint64_t xuid, uint8_t answer,
    const uint8_t kid[8], uint32_t head)
{
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_FRIEND_OP, packet, capacity, LIVE_FRIEND_OP_BYTES, &at);
    if (slot == NULL) return 0u;
    slot->op = op;
    slot->xuid = xuid;
    slot->answer = answer;
    memcpy(slot->kid, kid, 8u);
    slot->head = head;
    at[0] = op;
    put64be(at + 1u, xuid);
    at[9] = answer;
    memcpy(at + 10u, kid, 8u);
    return send_started(slot, packet, LIVE_FRIEND_OP_BYTES);
}

static uint32_t build_feedback(uint8_t *packet, size_t capacity, uint64_t xuid, uint32_t type)
{
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_FEEDBACK, packet, capacity, LIVE_FEEDBACK_BYTES, &at);
    if (slot == NULL) return 0u;
    put64be(at, xuid);
    put32be(at + 8u, type);
    return send_started(slot, packet, LIVE_FEEDBACK_BYTES);
}

static uint32_t build_stat_write(uint8_t *packet, size_t capacity, uint32_t board, uint64_t xuid,
    const RecompLiveStat *stats, uint32_t count)
{
    const size_t size = LIVE_STAT_WRITE_BYTES + count * LIVE_STAT_ITEM_BYTES;
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_STAT_WRITE, packet, capacity, size, &at);
    if (slot == NULL) return 0u;
    put32be(at, board);
    put64be(at + 4u, xuid);
    at[12] = (uint8_t)count;
    for (uint32_t i = 0u; i < count; ++i) {
        uint8_t *item = at + 13u + i * LIVE_STAT_ITEM_BYTES;
        put16be(item, stats[i].id);
        item[2] = stats[i].type;
        put64be(item + 3u, (uint64_t)stats[i].value);
    }
    return send_started(slot, packet, size);
}

static uint32_t build_stat_read(uint8_t *packet, size_t capacity, uint32_t board, const uint64_t *xuids,
    uint32_t count)
{
    const size_t size = LIVE_STAT_READ_BYTES + count * 8u;
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_STAT_READ, packet, capacity, size, &at);
    if (slot == NULL) return 0u;
    put32be(at, board);
    at[4] = (uint8_t)count;
    for (uint32_t i = 0u; i < count; ++i) put64be(at + 5u + i * 8u, xuids[i]);
    return send_started(slot, packet, size);
}

static uint32_t build_leaders(uint8_t *packet, size_t capacity, uint32_t board, uint64_t pivot, uint32_t first,
    uint32_t count)
{
    uint8_t *at;
    LiveRequestState *slot = start_request(LIVE_LEADERS, packet, capacity, LIVE_LEADERS_BYTES, &at);
    if (slot == NULL) return 0u;
    put32be(at, board);
    put64be(at + 4u, pivot);
    put32be(at + 12u, first);
    at[16] = (uint8_t)count;
    return send_started(slot, packet, LIVE_LEADERS_BYTES);
}

/* A request the client refuses before sending: its poll says why. */
static uint32_t refused_request(uint8_t kind, uint32_t hresult)
{
    uint32_t id;
    LiveRequestState *slot = new_request(kind, &id);
    if (slot != NULL) finish_request(slot, hresult);
    return id;
}

/* --- answers --- */

static void sign_out(void);

/* The matchmaker's nonce for a logon: its LOGON takes the CHALLENGE's place in
   the slot, inside the same 5 s. */
static void handle_nonce(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    uint8_t packet[LIVE_LOGON_BYTES];
    if (size < LIVE_CHALLENGED_BYTES || get32be(body) != slot->id) return;
    /* A NONCE said again, or one for a logon that has ended: its LOGON is out or not wanted. */
    if (slot->kind != LIVE_LOGON || slot->status != RECOMP_LIVE_PENDING || slot->packet[5] != LIVE_CHALLENGE) return;
    if (slot->owned && !live.logged_on) { /* a heartbeat the player's logoff overtook */
        finish_request(slot, LIVE_HRESULT_FAIL);
        return;
    }
    const bool registered = body[4] != 0u;
    if (!registered && (live.server_known || recomp_live_identity_knows_server(&live.identity, live.server))) {
        /* This account registered with this matchmaker before, so the proof
           stays here: a NONCE forged from the server's address says "no
           account" to be sent it. The logon ends as a refused one does, and a
           heartbeat signs the account out as its refusal would. */
        fprintf(stderr, "recomp live: %s says this account does not exist, but it has logged on there before "
            "(or %s cannot be read). Its proof was withheld to protect the account. If that server lost its "
            "accounts, remove the line \"%s\" from that file to register again\n",
            live.server, live.identity.servers, live.server);
        if (slot->owned) sign_out();
        finish_request(slot, LIVE_HRESULT_ACCESSDENIED);
        return;
    }
    if (!build_logon(packet, slot->id, registered, body + 5u)) {
        finish_request(slot, LIVE_HRESULT_FAIL);
        return;
    }
    memcpy(slot->packet, packet, sizeof packet);
    slot->size = LIVE_LOGON_BYTES;
    slot->last_ms = live.now_ms;
    send_packet(slot->packet, slot->size);
}

/* The matchmaker's signed nonce for an Ed25519 logon. The signature covers
   the nonce, the request and XUID the ED_CHALLENGE sent, and whether the
   account exists, under the key the server first signed with, which is pinned
   then. An answer under another key, or with a bad signature, is dropped: a
   forged one neither logs on nor ends the wait for the real one. */
static void handle_ed_nonce(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    static const char label[] = "doa2u-nonce";
    enum { LABEL = sizeof label - 1u };
    uint8_t packet[LIVE_ED_UPGRADE_BYTES], message[LABEL + LIVE_NONCE_BYTES + 4u + 8u + 1u];
    if (size < LIVE_ED_NONCED_BYTES || get32be(body) != slot->id) return;
    if (slot->kind != LIVE_LOGON || slot->status != RECOMP_LIVE_PENDING || slot->packet[5] != LIVE_ED_CHALLENGE) {
        return;
    }
    if (slot->owned && !live.logged_on) { /* a fresh logon the player's logoff overtook */
        finish_request(slot, LIVE_HRESULT_FAIL);
        return;
    }
    const uint8_t status = body[4];
    const uint64_t xuid = get64be(body + 5u);
    const bool valid_xuid =
        (status == LIVE_ED_STATUS_NEW && xuid == live.identity.ed_xuid) ||
        (status == LIVE_ED_STATUS_KNOWN && (xuid == live.identity.ed_xuid || xuid == live.identity.xuid)) ||
        (status == LIVE_ED_STATUS_UPGRADE && xuid == live.identity.xuid);
    if (!valid_xuid || xuid == 0u) return;
    const uint8_t *nonce = body + 13u;
    const uint8_t *key = nonce + LIVE_NONCE_BYTES, *signature = key + RECOMP_ED25519_KEY_BYTES;
    memcpy(message, label, LABEL);
    memcpy(message + LABEL, nonce, LIVE_NONCE_BYTES);
    put32be(message + LABEL + LIVE_NONCE_BYTES, slot->id);
    put64be(message + LABEL + LIVE_NONCE_BYTES + 4u, xuid);
    message[sizeof message - 1u] = status;
    if (!recomp_ed25519_verify(key, message, sizeof message, signature)) return;
    if (live.pin < 0 || (live.pin > 0 && memcmp(key, live.server_key, sizeof live.server_key) != 0)) {
        if (!live.key_refused) {
            if (live.pin < 0)
                fprintf(stderr, "recomp live: %s cannot be read, so %s's key cannot be checked and its answer was "
                    "refused\n", live.identity.servers, live.server);
            else
                fprintf(stderr, "recomp live: %s answered under a key other than the one it first signed with, "
                    "which %s pins, so the answer was refused. If that server's operator replaced its key, remove "
                    "its line from that file\n", live.server, live.identity.servers);
        }
        live.key_refused = true;
        return;
    }
    slot->xuid = xuid;
    memcpy(slot->server_key, key, sizeof slot->server_key);
    const size_t built = status == LIVE_ED_STATUS_UPGRADE ? LIVE_ED_UPGRADE_BYTES : LIVE_ED_LOGON_BYTES;
    const bool ok = status == LIVE_ED_STATUS_UPGRADE
        ? build_ed_upgrade(packet, slot->id, xuid, nonce, key)
        : build_ed_logon(packet, slot->id, xuid, nonce);
    if (!ok) {
        finish_request(slot, LIVE_HRESULT_FAIL);
        return;
    }
    memcpy(slot->packet, packet, built);
    slot->size = (uint16_t)built;
    slot->last_ms = live.now_ms;
    send_packet(slot->packet, slot->size);
}

/* A matchmaker's key is pinned once an Ed25519 logon it signed for succeeds. */
static void pin_server_key(const uint8_t key[RECOMP_LIVE_ED_KEY_BYTES])
{
    if (live.pin > 0) return;
    memcpy(live.server_key, key, sizeof live.server_key);
    live.pin = 1;
    if (!recomp_live_identity_pin_server(&live.identity, live.server, key))
        fprintf(stderr, "recomp live: cannot write %s, so %s's key is pinned only until the game closes\n",
            live.identity.servers, live.server);
}

static void handle_heartbeat(const LiveRequestState *slot, const uint8_t *body);

static void handle_logged(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_LOGGED_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    if (hresult == 0u && (slot->packet[5] == LIVE_ED_LOGON || slot->packet[5] == LIVE_ED_UPGRADE)) {
        pin_server_key(slot->server_key);
        if (slot->xuid != 0u && live.user.xuid != slot->xuid) {
            live.user.xuid = slot->xuid;
            fill_address(&live.user);
        }
    }
    if (slot->owned) {
        handle_heartbeat(slot, body);
        finish_request(slot, hresult);
        return;
    }
    memcpy(&slot->virtual_ina, body + 8u, 4u);
    if (body[12] > 15u) return;
    copy_tag_n(slot->gamertag, body + 13u, body[12]);
    if (hresult == 0u) {
        live.virtual_ina = slot->virtual_ina;
        live.logged_on = true;
        live.heartbeat_ms = live.now_ms;
        live.heartbeat_due = false;
        live.lan_due = true;
        if (slot->gamertag[0] != '\0') memcpy(live.user.gamertag, slot->gamertag, RECOMP_LIVE_GAMERTAG_BYTES);
        fill_address(&live.user);
        recomp_live_transport_set_local(live.virtual_ina);
        /* From here on this matchmaker has the account, and is never sent the proof again. */
        live.server_known = true;
        if (live.legacy && !recomp_live_identity_remember_server(&live.identity, live.server))
            fprintf(stderr, "recomp live: cannot write %s, so %s is remembered only until the game closes: after "
                "that an answer forged as its own can still ask for this account's proof\n",
                live.identity.servers, live.server);
    }
    finish_request(slot, hresult);
}

static void handle_session_ok(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_SESSION_OK_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    if (hresult == 0u) {
        memcpy(slot->session.kid, body + 8u, 8u);
        memcpy(slot->session.key, body + 16u, 16u);
    }
    finish_request(slot, hresult);
}

static void handle_result(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_RESULT_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    const uint32_t index = body[8], total = body[9];
    if (hresult != 0u || total == 0u) {
        slot->total = total;
        finish_request(slot, hresult);
        return;
    }
    if (slot->count != 0u && total != slot->total) return;
    if (size < LIVE_RESULT_ROW_BYTES || index >= total || index >= RECOMP_LIVE_MAX_RESULTS) return;
    slot->total = total;
    const uint8_t *row = body + 10u;
    const uint32_t attributes_size = get16be(row + 68u);
    if (attributes_size > RECOMP_LIVE_ATTRIBUTES_BYTES || size < LIVE_RESULT_ROW_BYTES + attributes_size) return;
    RecompLiveSession *session = &slot->answer_at.sessions[index];
    memset(session, 0, sizeof *session);
    memcpy(session->id.kid, row, 8u);
    memcpy(session->id.key, row + 8u, 16u);
    session->host.xuid = get64be(row + 24u);
    copy_tag(session->host.gamertag, row + 32u);
    memcpy(&session->host.address.virtual_ina, row + 48u, 4u);
    session->host.address.port = LIVE_PORT;
    for (unsigned i = 0u; i < RECOMP_LIVE_SESSION_SLOTS; ++i) session->slots[i] = get32be(row + 52u + 4u * i);
    session->attributes_size = attributes_size;
    memcpy(session->attributes, row + 70u, attributes_size);
    if (mark_row(slot, index) && slot->count == slot->total) finish_request(slot, 0u);
}

static void refresh_friend_list(const LiveRequestState *slot)
{
    live.friend_count = slot->count < RECOMP_LIVE_MAX_FRIENDS ? slot->count : RECOMP_LIVE_MAX_FRIENDS;
    for (uint32_t i = 0u; i < live.friend_count; ++i) live.friends[i] = slot->answer_at.friends[i];
}

static void handle_friend(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_FRIEND_BYTES || get32be(body) != slot->id) return;
    const uint32_t index = body[4], total = body[5];
    if (total == 0u) {
        slot->total = 0u;
        live.friend_count = 0u;
        finish_request(slot, 0u);
        return;
    }
    if (slot->count != 0u && total != slot->total) return;
    if (index >= total || index >= RECOMP_LIVE_MAX_FRIENDS) return;
    slot->total = total;
    RecompLiveFriend *friend_row = &slot->answer_at.friends[index];
    memset(friend_row, 0, sizeof *friend_row);
    friend_row->xuid = get64be(body + 6u);
    copy_tag(friend_row->gamertag, body + 14u);
    friend_row->flags = get32be(body + 30u);
    friend_row->title_id = get32be(body + 34u);
    memcpy(friend_row->session_kid, body + 38u, 8u);
    if ((friend_row->flags & RECOMP_LIVE_FRIEND_RECEIVED_INVITE) != 0u)
        remember_invite(friend_row->xuid, friend_row->session_kid);
    if (mark_row(slot, index) && slot->count == slot->total) {
        refresh_friend_list(slot);
        finish_request(slot, 0u);
    }
}

static void handle_done(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_DONE_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    if (slot->sub_count != 0u) { /* a group's own invite: its children decide the rest */
        slot->own_done = true;
        slot->own_hresult = hresult;
        settle_group(slot_index(slot));
        return;
    }
    if (hresult == 0u && slot->kind == LIVE_FRIEND_OP && slot->op == 6u && slot->answer == 1u) {
        /* The invite this player accepted, which the game asks for once outside the room. */
        memset(&live.accepted, 0, sizeof live.accepted);
        live.accepted.xuid = slot->xuid;
        live.accepted.flags = RECOMP_LIVE_FRIEND_INVITE_ACCEPTED;
        memcpy(live.accepted.session_kid, slot->kid, 8u);
        for (uint32_t i = 0u; i < live.friend_count; ++i)
            if (live.friends[i].xuid == slot->xuid) live.accepted = live.friends[i];
        live.accepted.flags |= RECOMP_LIVE_FRIEND_INVITE_ACCEPTED;
        memcpy(live.accepted.session_kid, slot->kid, 8u);
        live.has_accepted = true;
    }
    finish_request(slot, hresult);
    if (slot->head != 0u) settle_group(slot->head - 1u); /* a group child answered */
}

static void handle_mutelist(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_MUTELIST_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    const uint32_t count = body[8];
    if (hresult != 0u || size < LIVE_MUTELIST_BYTES + count * 8u) {
        finish_request(slot, hresult != 0u ? hresult : LIVE_HRESULT_FAIL);
        return;
    }
    live.mute_count = count < RECOMP_LIVE_MAX_MUTES ? count : RECOMP_LIVE_MAX_MUTES;
    for (uint32_t i = 0u; i < live.mute_count; ++i) live.mutes[i] = get64be(body + 9u + i * 8u);
    finish_request(slot, 0u);
}

static void handle_statrow(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (size < LIVE_STATROW_BYTES || get32be(body) != slot->id) return;
    const uint32_t hresult = get32be(body + 4u);
    const uint32_t index = body[8], total = body[9];
    if (hresult != 0u || total == 0u) {
        slot->total = total;
        slot->board_total = get32be(body + 10u);
        finish_request(slot, hresult);
        return;
    }
    const uint32_t count = body[42];
    if (slot->count != 0u && total != slot->total) return;
    if (index >= total || index >= RECOMP_LIVE_MAX_LEADER_ROWS ||
        size < LIVE_STATROW_BYTES + count * LIVE_STAT_BYTES) return;
    slot->total = total;
    slot->board_total = get32be(body + 10u);
    RecompLiveLeaderRow *row = &slot->answer_at.rows[index];
    memset(row, 0, sizeof *row);
    row->xuid = get64be(body + 14u);
    copy_tag(row->gamertag, body + 22u);
    row->rank = get32be(body + 38u);
    row->stat_count = count;
    if (count > RECOMP_LIVE_MAX_STAT_ATTRS) {
        /* The server holds at most 64 a row, RECOMP_LIVE_MAX_STAT_ATTRS. */
        fprintf(stderr, "recomp live: STATROW has %u stats, keeping %u\n", count,
            (unsigned)RECOMP_LIVE_MAX_STAT_ATTRS);
        row->stat_count = RECOMP_LIVE_MAX_STAT_ATTRS;
    }
    for (uint32_t i = 0u; i < row->stat_count; ++i) {
        const uint8_t *stat = body + 43u + i * LIVE_STAT_BYTES;
        const uint8_t type = stat[2];
        row->stats[i].id = get16be(stat);
        /* Only the library's numeric types: a string stat would carry a
           pointer that is meaningless across hosts, so zero it instead. */
        if (type >= 1u && type <= 3u) {
            row->stats[i].type = type;
            row->stats[i].value = (int64_t)get64be(stat + 3u);
        } else {
            row->stats[i].type = 0u;
            row->stats[i].value = 0;
        }
    }
    if (mark_row(slot, index) && slot->count == slot->total) finish_request(slot, 0u);
}

static void handle_push(const uint8_t *body, size_t size)
{
    if (size < LIVE_PUSH_BYTES) return;
    const uint8_t type = body[0];
    const uint64_t xuid = get64be(body + 1u);
    if (type == 2u) remember_invite(xuid, body + 9u); /* an invite arrived: keep its kid to answer */
    if (live.friends_asking_count != 0u) return; /* a re-enumeration is already on its way */
    uint8_t packet[LIVE_QUERY_BYTES];
    const uint32_t id = build_query(LIVE_FRIENDS, packet, sizeof packet);
    LiveRequestState *slot = find_request(id);
    if (slot != NULL) slot->owned = true;
}

/* An LPEER's IPv4 endpoint: address and port, network order; port 0 is none. */
static RecompNetAddr lpeer_endpoint(const uint8_t *at)
{
    uint32_t address;
    uint16_t port;
    memcpy(&address, at, 4u);
    memcpy(&port, at + 4u, 2u);
    if (port == 0u) {
        RecompNetAddr none;
        memset(&none, 0, sizeof none);
        return none;
    }
    return recomp_net_addr_from_ipv4(address, port);
}

/* An LPEER6 endpoint; an unknown family is none. */
static RecompNetAddr lpeer6_endpoint(const uint8_t *at)
{
    RecompNetAddr address;
    memset(&address, 0, sizeof address);
    if (at[0] != 4u && at[0] != 6u) return address;
    address.family = at[0];
    memcpy(address.bytes, at + 1u, at[0] == 6u ? 16u : 4u);
    memcpy(&address.port, at + 17u, 2u);
    return address;
}

static void introduce(const RecompLivePeerIntro *intro)
{
    if (intro->virtual_ina == 0u || intro->virtual_ina == live.virtual_ina) return;
    recomp_live_transport_peer(intro);
    /* The joiner's LPEER reaches the host, which did not ask for it: one
       CONNECT back makes the pairing two-sided and grants each side the
       other's stats. So does a new pairing with a known player, a rematch
       after the old one lapsed. This side's own ask, or the same pairing
       again, is left alone, so LPEERs never start a ping-pong of CONNECTs. */
    LiveConnect *ask = connect_find(intro->virtual_ina);
    if (ask == NULL || (!ask->repeating && memcmp(ask->token, intro->token, sizeof ask->token) != 0)) {
        ask_connect(intro->virtual_ina);
        ask = connect_find(intro->virtual_ina);
    }
    if (ask != NULL) memcpy(ask->token, intro->token, sizeof ask->token);
}

static void handle_lpeer(const uint8_t *body, size_t size)
{
    /* Ignore late LPEER packets after logoff: no peer outlives the session, and
       punching with local_ina == 0 fails and leaves a stale relayed slot behind. */
    if (!live.logged_on || size < LIVE_LPEER_BYTES) return;
    RecompLivePeerIntro intro;
    memset(&intro, 0, sizeof intro);
    memcpy(&intro.virtual_ina, body, 4u);
    intro.public_endpoint = lpeer_endpoint(body + 4u);
    intro.lan_endpoint = lpeer_endpoint(body + 10u);
    memcpy(intro.token, body + 16u, 8u);
    intro.relay = body[24] != 0u;
    introduce(&intro);
}

static void handle_lpeer6(const uint8_t *body, size_t size)
{
    if (size < LIVE_LPEER6_BYTES) return;
    RecompLivePeerIntro intro;
    memset(&intro, 0, sizeof intro);
    memcpy(&intro.virtual_ina, body, 4u);
    intro.public_endpoint = lpeer6_endpoint(body + 4u);
    intro.lan_endpoint = lpeer6_endpoint(body + 4u + LIVE_LPEER6_ENDPOINT);
    memcpy(intro.token, body + 4u + 2u * LIVE_LPEER6_ENDPOINT, 8u);
    intro.relay = body[LIVE_LPEER6_BYTES - 1u] != 0u;
    introduce(&intro);
}

/* Drops the account and every route it introduced, as a logoff does. */
static void sign_out(void)
{
    live.logged_on = false;
    live.lan_sent = false;
    live.virtual_ina = 0u;
    live.presence = 0u;
    memset(live.presence_kid, 0, sizeof live.presence_kid);
    fill_address(&live.user);
    recomp_live_transport_set_local(0u);
    /* No peer or route outlives the account that introduced it. */
    recomp_live_transport_forget(0u);
    memset(live.connects, 0, sizeof live.connects);
}

/* The LOGGED of a heartbeat, or of a logon the client started itself: a new
   virtual address is adopted here and the transport told. One that a logoff
   overtook changes nothing. */
static void handle_heartbeat(const LiveRequestState *slot, const uint8_t *body)
{
    if (!live.logged_on) return;
    const uint32_t hresult = get32be(body + 4u);
    if (hresult != 0u && slot->kind == LIVE_HEARTBEAT) {
        /* The matchmaker does not know this socket as the account any more: it
           restarted, or a NAT moved the socket. A fresh signed logon takes the
           heartbeat's place, and only its refusal signs the account out. */
        fprintf(stderr, "recomp live: the matchmaker asked this account to log on again\n");
        const uint32_t id = start_logon(true);
        LiveRequestState *relog = id != 0u ? find_request(id) : NULL;
        if (relog != NULL) relog->relogon = true;
        else sign_out();
        return;
    }
    if (hresult != 0u) {
        /* The matchmaker no longer accepts this account, as a logon it refused
           would have said: the game's Live pages report no account again. */
        fprintf(stderr, "recomp live: the matchmaker ended this account's session (0x%08x)\n",
            (unsigned)hresult);
        sign_out();
        return;
    }
    uint32_t virtual_ina;
    memcpy(&virtual_ina, body + 8u, 4u);
    if (virtual_ina == 0u || virtual_ina == live.virtual_ina) return;
    live.virtual_ina = virtual_ina;
    fill_address(&live.user);
    recomp_live_transport_set_local(virtual_ina);
    fprintf(stderr, "recomp live: the matchmaker moved this player to a new address\n");
}

static void handle_chat_msg(const uint8_t *body, size_t size)
{
    if (live_chat_handler == NULL || size < LIVE_CHAT_MSG_BYTES) return;
    const uint8_t *kid = body;
    const uint64_t xuid = get64be(body + 8u);
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    copy_tag(gamertag, body + 16u);
    const size_t length = body[32];
    if (length == 0u || length > RECOMP_LIVE_CHAT_MAX_BYTES || size != LIVE_CHAT_MSG_BYTES + length) return;
    char text[RECOMP_LIVE_CHAT_MAX_BYTES + 1u];
    memcpy(text, body + LIVE_CHAT_MSG_BYTES, length);
    text[length] = '\0';
    live_chat_handler(kid, xuid, gamertag, text);
}

static void handle_tv_row(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (slot->kind != LIVE_TV_LIST) return;
    uint32_t req = 0u, hresult = 0u;
    uint8_t index = 0u, total = 0u;
    RecompLiveTvRow row;
    if (!recomp_live_tv_decode_row(body, size, &req, &hresult, &index, &total, &row) || req != slot->id) return;
    if (hresult != 0u || total == 0u) {
        slot->total = total;
        finish_request(slot, hresult);
        return;
    }
    if ((slot->count != 0u && total != slot->total) || index >= total || index >= RECOMP_LIVE_MAX_RESULTS) return;
    slot->total = total;
    slot->answer_at.tv_rows[index] = row;
    if (mark_row(slot, index) && slot->count == slot->total) finish_request(slot, 0u);
}

static void handle_tv_status(LiveRequestState *slot, const uint8_t *body, size_t size)
{
    if (slot->kind != LIVE_TV_WATCH) return;
    uint32_t req = 0u, hresult = 0u;
    if (!recomp_live_tv_decode_status(body, size, &req, &hresult, &slot->answer_at.tv_status) || req != slot->id) return;
    finish_request(slot, hresult);
}

static void handle_tv_state(const uint8_t *body, size_t size)
{
    RecompLiveTvState st;
    if (live.tv_callbacks.on_state != NULL && recomp_live_tv_decode_state(body, size, &st))
        live.tv_callbacks.on_state(&st, live.tv_callbacks.user);
}

static void handle_tv_frame(const uint8_t *body, size_t size)
{
    RecompLiveTvFrame frame;
    if (live.tv_callbacks.on_frame != NULL && recomp_live_tv_decode_frame(body, size, &frame))
        live.tv_callbacks.on_frame(&frame, live.tv_callbacks.user);
}

static void handle_tv_notify(const uint8_t *body, size_t size)
{
    RecompLiveTvNotify notify;
    if (live.tv_callbacks.on_notify != NULL && recomp_live_tv_decode_notify(body, size, &notify))
        live.tv_callbacks.on_notify(&notify, live.tv_callbacks.user);
}

static void handle_answer(uint8_t kind, const uint8_t *body, size_t size)
{
    if (kind == LIVE_PUSH) {
        handle_push(body, size);
        return;
    }
    if (kind == LIVE_LPEER) {
        handle_lpeer(body, size);
        return;
    }
    if (kind == LIVE_LPEER6) {
        handle_lpeer6(body, size);
        return;
    }
    if (kind == LIVE_CHAT_MSG) {
        handle_chat_msg(body, size);
        return;
    }
    if (kind == LIVE_TV_STATE) {
        handle_tv_state(body, size);
        return;
    }
    if (kind == LIVE_TV_FRAME) {
        handle_tv_frame(body, size);
        return;
    }
    if (kind == LIVE_TV_NOTIFY) {
        handle_tv_notify(body, size);
        return;
    }
    if (size < 4u) return;
    LiveRequestState *slot = find_request(get32be(body));
    if (slot == NULL) return; /* a late answer for a request the game already dropped */
    switch (kind) {
    case LIVE_NONCE: handle_nonce(slot, body, size); break;
    case LIVE_ED_NONCE: handle_ed_nonce(slot, body, size); break;
    case LIVE_LOGGED: handle_logged(slot, body, size); break;
    case LIVE_SESSION_OK: handle_session_ok(slot, body, size); break;
    case LIVE_RESULT: handle_result(slot, body, size); break;
    case LIVE_FRIEND: handle_friend(slot, body, size); break;
    case LIVE_DONE: handle_done(slot, body, size); break;
    case LIVE_MUTELIST: handle_mutelist(slot, body, size); break;
    case LIVE_STATROW: handle_statrow(slot, body, size); break;
    case LIVE_TV_ROW: handle_tv_row(slot, body, size); break;
    case LIVE_TV_STATUS: handle_tv_status(slot, body, size); break;
    default: break;
    }
    drop_owned(slot);
}

/* Every matchmaker packet the transport hands over. It has already dropped a
   packet without this socket's nonce, and has answered the server's COOKIE
   itself, so only the Live kinds are left. */
static void on_server_packet(const uint8_t *packet, size_t size)
{
    if (!live.attached || packet == NULL || size < MATCH_BODY) return;
    if (memcmp(packet, MATCH_MAGIC, sizeof MATCH_MAGIC) != 0 || packet[4] != MATCH_VERSION) return;
    handle_answer(packet[5], packet + MATCH_BODY, size - MATCH_BODY);
}

/* --- the backend --- */

static bool client_local_user(void *self, RecompLiveUser *user)
{
    (void)self;
    if (user == NULL) return false;
    fill_address(&live.user);
    *user = live.user;
    return true;
}

static RecompLiveRequest client_logon(void *self)
{
    (void)self;
    return start_logon(false);
}

static void client_logoff(void *self)
{
    (void)self;
    sign_out();
}

static RecompLiveRequest client_session_create(void *self, const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS],
    const uint8_t *attributes, uint32_t attributes_size)
{
    static const uint8_t zero_kid[8] = {0u};
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    (void)self;
    return build_session_put(packet, sizeof packet, zero_kid, slots, attributes, attributes_size);
}

static RecompLiveRequest client_session_update(void *self, const uint8_t kid[8],
    const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS], const uint8_t *attributes, uint32_t attributes_size)
{
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    (void)self;
    if (kid == NULL) return refused_request(LIVE_SESSION_PUT, LIVE_HRESULT_INVALIDARG);
    return build_session_put(packet, sizeof packet, kid, slots, attributes, attributes_size);
}

static RecompLiveRequest client_session_delete(void *self, const uint8_t kid[8])
{
    uint8_t packet[LIVE_SESSION_DEL_BYTES];
    (void)self;
    if (kid == NULL) return refused_request(LIVE_SESSION_DEL, LIVE_HRESULT_INVALIDARG);
    return build_session_del(packet, sizeof packet, kid);
}

static bool client_session_id(void *self, RecompLiveRequest request, RecompLiveSessionId *id)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL || id == NULL || slot->status != RECOMP_LIVE_DONE || slot->kind != LIVE_SESSION_PUT) return false;
    *id = slot->session;
    return true;
}

static RecompLiveRequest client_search(void *self, uint32_t procedure, const uint8_t *filters,
    uint32_t filters_size)
{
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    (void)self;
    if (filters == NULL && filters_size != 0u) return refused_request(LIVE_SEARCH, LIVE_HRESULT_INVALIDARG);
    if (filters_size > RECOMP_LIVE_PACKET_BYTES - LIVE_SEARCH_BYTES)
        return refused_request(LIVE_SEARCH, LIVE_HRESULT_INVALIDARG);
    return build_search(packet, sizeof packet, procedure, filters, filters_size);
}

static RecompLiveRequest client_find(void *self, const uint8_t kid[8])
{
    uint8_t packet[LIVE_FIND_BYTES];
    (void)self;
    if (kid == NULL) return refused_request(LIVE_FIND, LIVE_HRESULT_INVALIDARG);
    return build_find(packet, sizeof packet, kid);
}

static uint32_t client_results(void *self, RecompLiveRequest request, RecompLiveSession *out, uint32_t capacity)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL || slot->status != RECOMP_LIVE_DONE || out == NULL) return 0u;
    uint32_t count = slot->count < capacity ? slot->count : capacity;
    if (count > RECOMP_LIVE_MAX_RESULTS) count = RECOMP_LIVE_MAX_RESULTS;
    if (count != 0u) memcpy(out, slot->answer_at.sessions, count * sizeof *out);
    return count;
}

/* The first datagram to a player asks the matchmaker to pair this socket with
   it; the ask repeats until its LPEER arrives. */
static void client_connect(void *self, uint32_t virtual_ina)
{
    (void)self;
    ask_connect(virtual_ina);
}

static RecompLiveRequest client_friends_enumerate(void *self)
{
    uint8_t packet[LIVE_QUERY_BYTES];
    (void)self;
    return build_query(LIVE_FRIENDS, packet, sizeof packet);
}

static uint32_t client_friends(void *self, RecompLiveFriend *out, uint32_t capacity)
{
    (void)self;
    if (out == NULL) return 0u;
    const uint32_t count = live.friend_count < capacity ? live.friend_count : capacity;
    if (count != 0u) memcpy(out, live.friends, count * sizeof *out);
    return count;
}

static RecompLiveRequest client_friend_op(void *self, uint8_t op, uint64_t xuid, uint8_t answer, const uint8_t *kid)
{
    static const uint8_t zero_kid[8] = {0u};
    uint8_t packet[LIVE_FRIEND_OP_BYTES];
    (void)self;
    return build_friend_op(packet, sizeof packet, op, xuid, answer, kid != NULL ? kid : zero_kid, 0u);
}

static RecompLiveRequest client_friend_request(void *self, uint64_t xuid)
{
    return client_friend_op(self, 1u, xuid, 0u, NULL);
}

static RecompLiveRequest client_friend_answer(void *self, uint64_t xuid, RecompLiveAnswer answer)
{
    if (answer > RECOMP_LIVE_NEVER) return refused_request(LIVE_FRIEND_OP, LIVE_HRESULT_INVALIDARG);
    return client_friend_op(self, 2u, xuid, (uint8_t)answer, NULL);
}

static RecompLiveRequest client_friend_remove(void *self, uint64_t xuid)
{
    return client_friend_op(self, 3u, xuid, 0u, NULL);
}

/* One FRIEND_OP per friend; the head request is done when each one answered. */
static RecompLiveRequest client_invite_group(void *self, uint8_t op, const uint8_t kid[8], const uint64_t *xuids,
    uint32_t count)
{
    uint8_t packet[LIVE_GROUP_BYTES];
    (void)self;
    if (kid == NULL || xuids == NULL || count == 0u)
        return refused_request(LIVE_FRIEND_OP, LIVE_HRESULT_INVALIDARG);
    if (count > LIVE_GROUP_CHILDREN) return refused_request(LIVE_FRIEND_OP, LIVE_HRESULT_INVALIDARG);
    /* The invite is all or nothing: with a slot short, the friends that fit
       would be invited while the game is told the whole group went. */
    uint32_t free_slots = 0u;
    for (uint32_t i = 0u; i < LIVE_REQUEST_SLOTS; ++i)
        if (live.requests[i].id == 0u) ++free_slots;
    if (free_slots < count) return 0u;
    LiveRequestState *head = NULL;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t id = build_friend_op(packet, sizeof packet, op, xuids[i], 0u, kid, 0u);
        LiveRequestState *slot = find_request(id);
        if (slot == NULL) break;
        if (head == NULL) {
            head = slot;
            head->subs[head->sub_count++] = head->id; /* its own answer counts too */
            continue;
        }
        slot->head = slot_index(head) + 1u;
        head->subs[head->sub_count++] = slot->id;
    }
    return head != NULL ? head->id : 0u;
}

static RecompLiveRequest client_game_invite(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count)
{
    return client_invite_group(self, 4u, kid, xuids, count);
}

static RecompLiveRequest client_revoke_invite(void *self, const uint8_t kid[8], const uint64_t *xuids,
    uint32_t count)
{
    return client_invite_group(self, 5u, kid, xuids, count);
}

static RecompLiveRequest client_answer_invite(void *self, uint64_t xuid, RecompLiveAnswer answer)
{
    static const uint8_t zero_kid[8] = {0u};
    if (answer > RECOMP_LIVE_NEVER) return refused_request(LIVE_FRIEND_OP, LIVE_HRESULT_INVALIDARG);
    const uint8_t *kid = remembered_invite(xuid);
    return client_friend_op(self, 6u, xuid, (uint8_t)answer, kid != NULL ? kid : zero_kid);
}

static bool client_accepted_invite(void *self, RecompLiveFriend *from)
{
    (void)self;
    if (from == NULL || !live.has_accepted) return false;
    *from = live.accepted;
    return true;
}

static void client_presence(void *self, uint32_t state, const uint8_t kid[8])
{
    (void)self;
    live.presence = state;
    if (kid != NULL) memcpy(live.presence_kid, kid, 8u);
    else memset(live.presence_kid, 0, 8u);
    live.heartbeat_due = true;
}

static void client_members(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count)
{
    (void)self;
    if (count > LIVE_MAX_MEMBERS) count = LIVE_MAX_MEMBERS;
    if (count != 0u && (kid == NULL || xuids == NULL)) count = 0u;
    if (kid != NULL) memcpy(live.members_kid, kid, 8u);
    else memset(live.members_kid, 0, 8u);
    if (count != 0u) memcpy(live.members, xuids, count * sizeof xuids[0]);
    live.member_count = count;
    live.members_due = true;
}

static RecompLiveRequest client_mutelist(void *self)
{
    uint8_t packet[LIVE_QUERY_BYTES];
    (void)self;
    return build_query(LIVE_MUTES, packet, sizeof packet);
}

static uint32_t client_mutes(void *self, uint64_t *out, uint32_t capacity)
{
    (void)self;
    if (out == NULL) return 0u;
    const uint32_t count = live.mute_count < capacity ? live.mute_count : capacity;
    if (count != 0u) memcpy(out, live.mutes, count * sizeof *out);
    return count;
}

static RecompLiveRequest client_feedback(void *self, uint64_t xuid, uint32_t type)
{
    uint8_t packet[LIVE_FEEDBACK_BYTES];
    (void)self;
    if (xuid == 0u) return refused_request(LIVE_FEEDBACK, LIVE_HRESULT_INVALIDARG);
    return build_feedback(packet, sizeof packet, xuid, type);
}

static RecompLiveRequest client_stat_write(void *self, uint32_t board, uint64_t xuid, const RecompLiveStat *stats,
    uint32_t count)
{
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    (void)self;
    if (count > RECOMP_LIVE_MAX_STAT_ATTRS || (stats == NULL && count != 0u))
        return refused_request(LIVE_STAT_WRITE, LIVE_HRESULT_INVALIDARG);
    return build_stat_write(packet, sizeof packet, board, xuid, stats, count);
}

static RecompLiveRequest client_stat_read(void *self, uint32_t board, const uint64_t *xuids, uint32_t count)
{
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    (void)self;
    if (count > RECOMP_LIVE_MAX_LEADER_ROWS || (xuids == NULL && count != 0u))
        return refused_request(LIVE_STAT_READ, LIVE_HRESULT_INVALIDARG);
    return build_stat_read(packet, sizeof packet, board, xuids, count);
}

static uint32_t client_stat_results(void *self, RecompLiveRequest request, RecompLiveLeaderRow *out,
    uint32_t capacity)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL || slot->status != RECOMP_LIVE_DONE || out == NULL) return 0u;
    uint32_t count = slot->count < capacity ? slot->count : capacity;
    if (count > RECOMP_LIVE_MAX_LEADER_ROWS) count = RECOMP_LIVE_MAX_LEADER_ROWS;
    if (count != 0u) memcpy(out, slot->answer_at.rows, count * sizeof *out);
    return count;
}

static RecompLiveRequest client_leader_enumerate(void *self, uint32_t board, uint64_t pivot_xuid,
    uint32_t first_rank, uint32_t count)
{
    uint8_t packet[LIVE_LEADERS_BYTES];
    (void)self;
    if (count > RECOMP_LIVE_MAX_LEADER_ROWS) count = RECOMP_LIVE_MAX_LEADER_ROWS;
    return build_leaders(packet, sizeof packet, board, pivot_xuid, first_rank, count);
}

static uint32_t client_leader_total(void *self, RecompLiveRequest request)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    return slot != NULL ? slot->board_total : 0u;
}

static RecompLiveStatus client_poll(void *self, RecompLiveRequest request, uint32_t *hresult)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL) {
        if (hresult != NULL) *hresult = LIVE_HRESULT_FAIL;
        return RECOMP_LIVE_FAILED;
    }
    if (hresult != NULL) *hresult = slot->hresult;
    return (RecompLiveStatus)slot->status;
}

static void client_release(void *self, RecompLiveRequest request)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL) return;
    /* Clear every member pointing at this slot, even if not reachable through subs. */
    for (uint32_t i = 0u; i < LIVE_REQUEST_SLOTS; ++i) {
        LiveRequestState *other = &live.requests[i];
        if (other->head != 0u && other->head == slot_index(slot) + 1u) other->head = 0u;
    }
    /* The guest only holds the head of a group; its children are the client's
       to free once the head is released. */
    if (slot->sub_count != 0u) {
        for (uint32_t i = 0u; i < slot->sub_count; ++i) {
            if (slot->subs[i] == slot->id) continue;
            LiveRequestState *child = find_request(slot->subs[i]);
            if (child != NULL) clear_request(child);
        }
    }
    friends_ask_ended(slot);
    clear_request(slot);
}

static RecompLiveRequest client_tv_list(void *self)
{
    uint8_t packet[LIVE_TV_LIST_BYTES];
    (void)self;
    return build_query(LIVE_TV_LIST, packet, sizeof packet);
}

static uint32_t client_tv_rows(void *self, RecompLiveRequest request, RecompLiveTvRow *out, uint32_t capacity)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL || slot->status != RECOMP_LIVE_DONE || slot->kind != LIVE_TV_LIST || out == NULL) return 0u;
    uint32_t count = slot->count < capacity ? slot->count : capacity;
    if (count > RECOMP_LIVE_MAX_RESULTS) count = RECOMP_LIVE_MAX_RESULTS;
    if (count != 0u) memcpy(out, slot->answer_at.tv_rows, count * sizeof *out);
    return count;
}

static RecompLiveRequest client_tv_watch(void *self, const uint8_t kid[8], uint8_t action)
{
    static const uint8_t zero_kid[8] = {0u};
    uint8_t packet[LIVE_TV_WATCH_BYTES];
    uint8_t *body = NULL;
    (void)self;
    LiveRequestState *slot = start_request(LIVE_TV_WATCH, packet, sizeof packet, sizeof packet, &body);
    if (slot == NULL) return 0u;
    memcpy(body, kid != NULL ? kid : zero_kid, 8u);
    body[8] = action;
    return send_request(slot, packet, sizeof packet) ? slot->id : 0u;
}

static bool client_tv_status(void *self, RecompLiveRequest request, RecompLiveTvStatus *out)
{
    LiveRequestState *slot = find_request(request);
    (void)self;
    if (slot == NULL || out == NULL || slot->status != RECOMP_LIVE_DONE || slot->kind != LIVE_TV_WATCH) return false;
    *out = slot->answer_at.tv_status;
    return true;
}

static void client_tv_lobby_state(void *self, const RecompLiveTvState *state)
{
    (void)self;
    if (!live.logged_on || state == NULL) return;
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    const size_t size = recomp_live_tv_encode_lobby_state(packet, sizeof packet, next_request_id(), state);
    if (size != 0u) send_packet(packet, size);
}

static void client_tv_publish(void *self, const uint8_t kid[8], uint8_t stream_kind,
    const uint8_t *payload, uint16_t payload_size)
{
    (void)self;
    if (!live.logged_on) return;
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    const size_t size = recomp_live_tv_encode_publish(packet, sizeof packet, kid, stream_kind, payload, payload_size);
    if (size != 0u) send_packet(packet, size);
}

static void client_tv_score(void *self, const uint8_t kid[8], const RecompLiveTvScore *score)
{
    (void)self;
    if (!live.logged_on) return;
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    const size_t size = recomp_live_tv_encode_score(packet, sizeof packet, next_request_id(), kid, score);
    if (size != 0u) send_packet(packet, size);
}

static void client_tv_set_callbacks(void *self, const RecompLiveTvCallbacks *callbacks)
{
    (void)self;
    if (callbacks != NULL) live.tv_callbacks = *callbacks;
    else memset(&live.tv_callbacks, 0, sizeof live.tv_callbacks);
}

static void client_tick(void *self, uint64_t now_ms)
{
    (void)self;
    recomp_live_client_tick(now_ms);
}

/* A matchmaker that never answered an ED_CHALLENGE predates it: the rest of
   this run logs on with the HMAC account, whose own guard keeps its proof. A
   server whose key is pinned is known to have the newer logon, so a dropped
   answer there cannot force the older one. */
static void fall_back(LiveRequestState *slot)
{
    if (!live.legacy) {
        fprintf(stderr, "recomp live: %s does not answer an Ed25519 logon, so this account logs on there with "
            "its older key\n", live.server[0] != '\0' ? live.server : "the matchmaker");
        live.legacy = true;
        live.user.xuid = live.identity.xuid;
        fill_address(&live.user);
    }
    slot->packet[5] = LIVE_CHALLENGE;
    slot->size = LIVE_CHALLENGE_BYTES;
    put64be(slot->packet + MATCH_ASKED + 4u, live.identity.xuid);
    slot->last_ms = live.now_ms;
    send_packet(slot->packet, slot->size);
}

void recomp_live_client_tick(uint64_t now_ms)
{
    if (!live.attached) return;
    live.now_ms = now_ms;
    const bool beat = live.logged_on && (live.heartbeat_due || elapsed_ms(now_ms, live.heartbeat_ms) >= LIVE_HEARTBEAT_MS);
    if (beat) send_heartbeat();
    if (live.logged_on && (live.members_due || beat)) send_members(); /* an empty list too, so leaving survives a loss */
    if (live.logged_on && (live.lan_due || beat)) send_lan_endpoint();
    for (uint32_t i = 0u; i < LIVE_REQUEST_SLOTS; ++i) {
        LiveRequestState *slot = &live.requests[i];
        if (slot->id == 0u || slot->status != RECOMP_LIVE_PENDING) continue;
        if (slot->sent_ms == 0u) slot->sent_ms = slot->last_ms = now_ms; /* before the first tick */
        if (elapsed_ms(now_ms, slot->sent_ms) >= LIVE_TIMEOUT_MS) {
            if (slot->sub_count != 0u) {
                slot->own_done = true;
                slot->own_hresult = LIVE_HRESULT_TIMEOUT;
                settle_group(i);
            } else {
                finish_request(slot, LIVE_HRESULT_TIMEOUT);
            }
            if (slot->head != 0u) settle_group(slot->head - 1u);
            if (slot->relogon && live.logged_on) {
                fprintf(stderr, "recomp live: fresh logon timed out after heartbeat refusal, signing out\n");
                sign_out();
            }
            drop_owned(slot);
            continue;
        }
        if (slot->kind == LIVE_LOGON && slot->packet[5] == LIVE_ED_CHALLENGE && live.pin == 0 &&
            elapsed_ms(now_ms, slot->sent_ms) >= LIVE_ED_FALLBACK_MS) {
            fall_back(slot);
            continue;
        }
        if (elapsed_ms(now_ms, slot->last_ms) < LIVE_RETRY_MS || slot->size < MATCH_ASKED) continue;
        send_packet(slot->packet, slot->size);
        slot->last_ms = now_ms;
    }
    /* A pairing whose other player is not heard yet: say its CONNECT again,
       with the id the matchmaker cached, so a lost LPEER on either side does
       not hang the join. */
    for (uint32_t i = 0u; i < LIVE_CONNECT_SLOTS; ++i) {
        LiveConnect *ask = &live.connects[i];
        if (ask->virtual_ina == 0u || !ask->repeating) continue;
        if (recomp_live_transport_heard(ask->virtual_ina)) {
            ask->repeating = false;
            continue;
        }
        if (ask->last_ms == 0u) { /* asked before the first tick: start the clock */
            ask->last_ms = now_ms;
            ask->until_ms = now_ms + LIVE_CONNECT_GIVE_UP_MS;
        }
        if (now_ms >= ask->until_ms) {
            ask->repeating = false;
            continue;
        }
        if (elapsed_ms(now_ms, ask->last_ms) < LIVE_CONNECT_MS) continue;
        send_packet(ask->packet, ask->size);
        ask->last_ms = now_ms;
    }
}

void recomp_live_client_set_chat_handler(RecompLiveChatHandler handler)
{
    live_chat_handler = handler;
}

bool recomp_live_client_session_kid(uint8_t kid[8])
{
    if (!live.attached || !live.logged_on || (live.presence & 0x10u) == 0u) return false;
    bool nonzero = false;
    for (unsigned i = 0u; i < 8u; ++i)
        if (live.presence_kid[i] != 0u) nonzero = true;
    if (!nonzero) return false;
    if (kid != NULL) memcpy(kid, live.presence_kid, 8u);
    return true;
}

bool recomp_live_client_send_chat(const uint8_t kid[8], const char *text)
{
    if (!live.attached || !live.logged_on || kid == NULL || text == NULL) return false;
    const size_t length = strlen(text);
    if (length == 0u || length > RECOMP_LIVE_CHAT_MAX_BYTES) return false;
    uint8_t packet[LIVE_CHAT_BYTES + RECOMP_LIVE_CHAT_MAX_BYTES];
    const size_t total = LIVE_CHAT_BYTES + length;
    uint8_t *at = NULL;
    LiveRequestState *slot = start_request(LIVE_CHAT, packet, sizeof packet, total, &at);
    if (slot == NULL) return false;
    memcpy(at, kid, 8u);
    at[8] = (uint8_t)length;
    memcpy(at + 9u, text, length);
    slot->owned = true;
    return send_started(slot, packet, total) != 0u;
}

const RecompLiveBackend *recomp_live_client_attach(const RecompLiveIdentity *identity, const char *gamertag,
    const char *digest, const char *server)
{
    if (identity == NULL || identity->xuid == 0u) return NULL;
    /* The server list names a server by this string, so an identity that
       keeps one never logs on without it, or with it cut short: the guard
       against a forged "no account" NONCE would not find the server. */
    const size_t named = server != NULL ? strlen(server) : 0u;
    if (named >= sizeof live.server || (named == 0u && identity->servers[0] != '\0')) {
        fprintf(stderr, "recomp live: the matchmaker's name is %s, so this account's server list cannot "
            "name it\n", named == 0u ? "missing" : "too long");
        return NULL;
    }
    memset(&live, 0, sizeof live);
    live.identity = *identity;
    for (size_t i = 0u; server != NULL && server[i] != '\0' && i + 1u < sizeof live.server; ++i)
        live.server[i] = (char)tolower((unsigned char)server[i]);
    memset(live.digest, '0', sizeof live.digest);
    if (digest != NULL) {
        size_t length = 0u;
        while (digest[length] != '\0' && length < sizeof live.digest) ++length;
        memcpy(live.digest, digest, length);
    }
    live.legacy = identity->ed_xuid == 0u;
    live.user.xuid = live.legacy ? identity->xuid : identity->ed_xuid;
    if (!live.legacy) live.pin = recomp_live_identity_server_key(&live.identity, live.server, live.server_key);
    if (gamertag != NULL) {
        const size_t length = tag_length(gamertag);
        memcpy(live.user.gamertag, gamertag, length);
    }
    fill_address(&live.user);
    live.next_id = 0u;
    recomp_live_transport_set_server_handler(on_server_packet);
    live.backend.self = &live;
    live.backend.local_user = client_local_user;
    live.backend.logon = client_logon;
    live.backend.logoff = client_logoff;
    live.backend.session_create = client_session_create;
    live.backend.session_update = client_session_update;
    live.backend.session_delete = client_session_delete;
    live.backend.session_id = client_session_id;
    live.backend.search = client_search;
    live.backend.find = client_find;
    live.backend.results = client_results;
    live.backend.connect = client_connect;
    live.backend.friends_enumerate = client_friends_enumerate;
    live.backend.friends = client_friends;
    live.backend.friend_request = client_friend_request;
    live.backend.friend_answer = client_friend_answer;
    live.backend.friend_remove = client_friend_remove;
    live.backend.game_invite = client_game_invite;
    live.backend.revoke_invite = client_revoke_invite;
    live.backend.answer_invite = client_answer_invite;
    live.backend.accepted_invite = client_accepted_invite;
    live.backend.presence = client_presence;
    live.backend.members = client_members;
    live.backend.tv_list = client_tv_list;
    live.backend.tv_rows = client_tv_rows;
    live.backend.tv_watch = client_tv_watch;
    live.backend.tv_status = client_tv_status;
    live.backend.tv_lobby_state = client_tv_lobby_state;
    live.backend.tv_publish = client_tv_publish;
    live.backend.tv_score = client_tv_score;
    live.backend.tv_set_callbacks = client_tv_set_callbacks;
    live.backend.mutelist = client_mutelist;
    live.backend.mutes = client_mutes;
    live.backend.feedback = client_feedback;
    live.backend.stat_write = client_stat_write;
    live.backend.stat_read = client_stat_read;
    live.backend.stat_results = client_stat_results;
    live.backend.leader_enumerate = client_leader_enumerate;
    live.backend.leader_total = client_leader_total;
    live.backend.poll = client_poll;
    live.backend.release = client_release;
    live.backend.tick = client_tick;
    live.attached = true;
    return &live.backend;
}

void recomp_live_client_detach(void)
{
    if (!live.attached) return;
    if (live.logged_on) {
        /* A zero session id logs off, so a quitting host leaves search results
           and friends' lists now instead of when its heartbeat lapses. */
        static const uint8_t logoff[8] = {0u};
        uint8_t packet[LIVE_SESSION_DEL_BYTES];
        (void)build_session_del(packet, sizeof packet, logoff);
    }
    recomp_live_transport_set_server_handler(NULL);
    live_chat_handler = NULL;
    memset(&live, 0, sizeof live);
}
