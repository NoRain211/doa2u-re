#ifndef DOA2U_RECOMP_MATCHMAKER_WIRE_H
#define DOA2U_RECOMP_MATCHMAKER_WIRE_H

/* What netplay.c, live_transport.c and live_client.c share: the matchmaker's
   packet framing and kind space (tools/matchmaker.py, docs/matchmaking.md).
   Socket-free, so the Live transport can frame a request without the rollback
   socket's types. Callers still use netplay.h and netplay_wire.h for the
   transport. */
#include <string.h>

#include "netplay.h"

/* The matchmaker's packets: "D2MM", version, kind, the client socket's
   nonce, then the server's cookie, then a body whose numbers are big endian.
   The kinds sit in their number order: 1..8 and 11 were the retired Versus
   rooms', 9..10 are the relay and cookie's, 12..33 are the Live
   client's (live_client.c, whose LIVE_ names they keep), 34 relays for Live,
   35..36 are the challenge every LOGON answers, 37..38 are reports nothing
   answers, 39 carries a search's QoS probes, 40 is LPEER6 for IPv6 peers,
   41..43 are the Ed25519 logon, 44 is its heartbeat, 45 upgrades an existing
   HMAC account to Ed25519 in place, 46..47 are session text chat, and 48..56
   are the DOA TV spectating kinds (tools/matchmaker_tv.py). The version is the
   room matchmaker's too, so a new Live kind does not change it: an older server
   gives an unknown kind no answer. */
static const uint8_t MATCH_MAGIC[4] = {'D', '2', 'M', 'M'};
enum {
    MATCH_VERSION = 2u,
    MATCH_RELAY = 9u, MATCH_COOKIE, /* 1..8 and 11 were the retired Versus rooms */
    LIVE_LOGON = 12u, LIVE_LOGGED, LIVE_SESSION_PUT, LIVE_SESSION_OK, LIVE_SESSION_DEL, LIVE_SEARCH,
    LIVE_RESULT, LIVE_FIND, LIVE_CONNECT, LIVE_LPEER, LIVE_FRIENDS, LIVE_FRIEND, LIVE_FRIEND_OP, LIVE_DONE,
    LIVE_PUSH, LIVE_MUTES, LIVE_MUTELIST, LIVE_FEEDBACK, LIVE_STAT_WRITE, LIVE_STAT_READ, LIVE_STATROW,
    LIVE_LEADERS,
    MATCH_LIVE_RELAY = 34u, /* the Live client asks for one addressee */
    LIVE_CHALLENGE = 35u, LIVE_NONCE,
    LIVE_MEMBERS = 37u, /* a host names who its game let into its session */
    LIVE_LAN_ENDPOINT = 38u, /* the socket's LAN address and port, for players behind one router */
    MATCH_SEARCH_QOS = 39u,  /* a QoS probe to a listed host, or its answer, through the server */
    LIVE_LPEER6 = 40u,       /* LPEER with IPv6 endpoints; an all-IPv4 pair still gets LPEER */
    LIVE_ED_CHALLENGE = 41u, LIVE_ED_NONCE, LIVE_ED_LOGON, LIVE_HEARTBEAT, LIVE_ED_UPGRADE,
    LIVE_CHAT = 46u, LIVE_CHAT_MSG, /* session text chat send and broadcast */
    LIVE_TV_LIST = 48u, LIVE_TV_ROW, LIVE_TV_WATCH, LIVE_TV_STATUS, LIVE_TV_LOBBY_STATE,
    LIVE_TV_STATE, LIVE_TV_PUBLISH, LIVE_TV_FRAME, LIVE_TV_NOTIFY,
    LIVE_TV_SCORE = 57u, /* a host's scoreboard, added to its lobby's TV rows */
    MATCH_HEADER = 6u,
    MATCH_BODY = MATCH_HEADER + RECOMP_NETPLAY_TOKEN_BYTES, /* after the nonce */
    MATCH_ASKED = MATCH_BODY + RECOMP_NETPLAY_TOKEN_BYTES,  /* after the cookie */
};
_Static_assert(LIVE_LEADERS + 1 == MATCH_LIVE_RELAY, "a Live kind added to the list takes LIVE_RELAY's number");

/* Writes a packet's start and returns where its body goes. */
static inline uint8_t *match_header(uint8_t *out, uint8_t kind, const uint8_t *nonce, const uint8_t *cookie)
{
    memcpy(out, MATCH_MAGIC, sizeof MATCH_MAGIC);
    out[4] = MATCH_VERSION;
    out[5] = kind;
    memcpy(out + MATCH_HEADER, nonce, RECOMP_NETPLAY_TOKEN_BYTES);
    memcpy(out + MATCH_BODY, cookie, RECOMP_NETPLAY_TOKEN_BYTES);
    return out + MATCH_ASKED;
}

/* A body's numbers are big endian. */
static inline void put16be(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)(value >> 8);
    out[1] = (uint8_t)value;
}

static inline void put32be(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0u; i < 4u; ++i) out[i] = (uint8_t)(value >> (24u - 8u * i));
}

static inline void put64be(uint8_t *out, uint64_t value)
{
    for (unsigned i = 0u; i < 8u; ++i) out[i] = (uint8_t)(value >> (56u - 8u * i));
}

static inline uint16_t get16be(const uint8_t *in)
{
    return (uint16_t)((uint16_t)in[0] << 8 | in[1]);
}

static inline uint32_t get32be(const uint8_t *in)
{
    return (uint32_t)in[0] << 24 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 8 | in[3];
}

static inline uint64_t get64be(const uint8_t *in)
{
    uint64_t value = 0u;
    for (unsigned i = 0u; i < 8u; ++i) value = value << 8 | in[i];
    return value;
}

/* Copies up to max (capped at out_size - 1) non-zero ASCII bytes and NUL-terminates. */
static inline void match_copy_tag_n(char *out, size_t out_size, const uint8_t *field, size_t max)
{
    size_t length = 0u;
    memset(out, 0, out_size);
    while (length < max && length + 1u < out_size && field[length] != 0u) {
        out[length] = (char)field[length];
        ++length;
    }
}

#endif
