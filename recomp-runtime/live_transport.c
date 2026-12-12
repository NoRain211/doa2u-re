/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Xbox Live's transport (live_transport.h). The game's one UDP socket on port
   1000 is carried as "D2GD" datagrams over the host's single Live socket,
   beside the matchmaker's "D2MM" packets (tools/matchmaker.py, docs/
   matchmaking.md) and the rollback session's "D2R2"/"D2BY"/"D2EN" packets on the
   same socket. The matchmaker must see the endpoint the peers punch to, so
   nothing here opens a second one.

   Reused from netplay.c: recomp_netplay_listen
   opens and randomizes the socket, recomp_netplay_resolve_addr looks up the
   server, netplay_send_raw sends, netplay_now_ms reads the clock, and the
   matchmaker's cookie/nonce framing is matchmaker_wire.h's, shared with
   netplay.c. Punching repeats
   to both endpoints the matchmaker gave, carries the pair token the LPEER
   handed both players so only a peer in this pairing sets the path, the first
   checked answer becomes it, and after 1.5 s the packets go through the
   server's relay (kind 34, naming one addressee). Host Opus voice rides the
   same routes as guest kind 4 (live_voice.c).
   A bound rollback session reaches its opponent through the same route (see
   netplay_wire.h), so a fight and its guest datagrams share one path.

   The transport is one instance per runner process; the test pairs it with a
   scripted peer and matchmaker on loopback.
   Everything runs on the frame thread: recomp_live_transport_pump once per
   frame, and from the guest's recvfrom, which never blocks. The one exception
   is the matchmaker's name lookup (LiveLookup), which blocks and so has a
   thread of its own. */

#include "live_transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#endif

#include "kernel_abi.h"
#include "live_backend.h"
#include "live_session.h"
#include "matchmaker_wire.h"
#include "netplay_wire.h"

/* live_xapi.h declares this with the rest of the guest's thunks; it is
   declared beside its definition so the shared Live headers stay unchanged. */
RecompFunction recomp_live_transport_lookup(uint32_t guest_address);

enum {
    /* The game's session holds up to 8 players; one entry per virtual address. */
    LIVE_PEERS = 8,
    /* Game datagrams held per peer until its path works. The game repeats what
       matters (lockstep resends, results) and a punch normally answers in
       well under a frame, so this only has to cover a connect in progress. */
    LIVE_PEER_QUEUE = 16,
    /* Datagrams waiting for the guest's next recvfrom. A lockstep batch
       arrives twice, so this holds as many frames of them as 32 did of one. */
    LIVE_GUEST_QUEUE = 64,
    /* The game's datagram, and the largest one it sends. */
    LIVE_GUEST_BYTES = 1200,
    /* What each session frame received the first time it ran, so a frame run
       again after a rewind receives the same datagrams in the same order. */
    LIVE_RECV_LOG = 256,
    /* Netplay packets waiting for the bound rollback session. */
    LIVE_ROLLBACK_QUEUE = 32,
    /* The game's socket port, in the guest's XNADDR and its sockaddr_in. */
    LIVE_GUEST_PORT = 1000,
    /* The game's lockstep (type 9) runs the Live menus, character select
       included. A batch that does not arrive stalls both sides for 5 frames
       and a round trip, until the game asks for it again
       (online_lockstep_frame 0x298930), and a stalled frame reads no pad. So
       each batch goes out a second time: before the next lockstep datagram,
       or at the first pump this long after it, which is the next frame's. The
       game drops a batch it has (online_lockstep_receive 0x29c1b0), as does
       an older runner's. */
    LIVE_LOCKSTEP_BYTES = 0xf + 4 * 20, /* the id and batch, then at most 4 frames of pads */
    LIVE_LOCKSTEP_AGAIN_MS = 8u,
    /* Punching: repeat to both endpoints this often, and relay after this long. */
    LIVE_PUNCH_MS = 100u,
    LIVE_PUNCH_GIVE_UP_MS = 1500u,
    /* A relayed peer punches this often for LIVE_UPGRADE_WINDOW_MS after
       falling back, then every LIVE_UPGRADE_SLOW_PUNCH_MS while traffic still
       flows, and moves back to the direct path when a checked answer comes. */
    LIVE_UPGRADE_PUNCH_MS = 2000u,
    LIVE_UPGRADE_SLOW_PUNCH_MS = 15000u,
    LIVE_UPGRADE_WINDOW_MS = 30000u,
    /* A connected peer ignores in-flight relayed packets for this long after
       its last verified direct packet, then falls back to the relay if direct
       traffic has gone quiet. */
    LIVE_DIRECT_GRACE_MS = 500u,
    /* The game sent but nothing checked has come back for this long: ask the
       matchmaker for the other player again, at most this often. */
    LIVE_SILENT_MS = 10000u,
    /* The matchmaker's cap: a Live request is at most this long, and a relay's
       whole packet at most MATCH_ASKED more, tools/matchmaker.py. */
    LIVE_MATCH_BYTES = 1200,

    /* QoS probes on the peer routes. The game asks for 8 probes per address
       but only reads the median; 5 at 100 ms settle inside 650 ms and leave
       the fight-start wait short. Two answers are the least a median can be
       trusted from; fewer fall back to the shipped 50 ms. A peer that is
       introduced but still punching gets this long to open a path first. */
    LIVE_QOS_PROBE_MS = 100u,
    LIVE_QOS_WINDOW_MS = 650u,
    LIVE_QOS_PATH_MS = 1500u,
    LIVE_QOS_MIN_REPLIES = 2u,
    LIVE_QOS_BODY_BYTES = 5u, /* tag u16, entry, sequence, flags */
    LIVE_QOS_RTT_MAX_MS = 1000u,
    LIVE_QOS_FALLBACK_RTT_MS = 50u,
    LIVE_QOS_NO_REPLY_RTT_MS = 0xffffu,
    /* The Live log counts each peer's game datagrams by type (0-21, then one
       slot for the rest) and says them this often. */
    LIVE_LOG_TYPES = 23,
    LIVE_LOG_MS = 10000u,
    /* Host voice (GUEST_VOICE): the HELLO's repeat until the peer answers in
       kind, and the received packets waiting for live_voice.c. An Opus frame
       is under 200 bytes at the voice bitrate. */
    LIVE_VOICE_HELLO_MS = 2000u,
    LIVE_VOICE_QUEUE = 32,
    LIVE_VOICE_STALE_MS = 200u, /* a queued frame this old is dropped */
    LIVE_VOICE_BYTES = 512,
};

/* The guest's datagram: magic, kind, the sender's virtual address and port
   (network order, as the guest's sockaddr_in holds them), then the body. A
   game datagram's body is the game's own; a punch's is the pair token, and a
   punch never reaches the game, whatever its token. */
static const uint8_t GUEST_MAGIC[4] = {'D', '2', 'G', 'D'};
enum {
    GUEST_VERSION = 1u, /* a game datagram */
    GUEST_PUNCH = 2u,
    GUEST_QOS = 3u,     /* a QoS probe or its answer; never reaches the game */
    /* Host Opus voice, [u8 version 1][u16 BE sequence][Opus frame]; never
       reaches the game. A body of only the first three bytes is the HELLO
       that tells the other runner this one plays Opus voice. */
    GUEST_VOICE = 4u,
    GUEST_VOICE_HEAD = 3u,
    GUEST_HEADER = 4u + 1u + 4u + 2u,
    /* The largest guest datagram the relay can carry: the server allows a
       whole request of LIVE_MATCH_BYTES, and the addressee and this header
       come out of it first. */
    LIVE_RELAY_BYTES = LIVE_MATCH_BYTES - 4u - GUEST_HEADER,
};

/* Winsock's error numbers, which the guest reads whatever the host platform. */
enum {
    LIVE_WSAEWOULDBLOCK = 10035u,
    LIVE_WSAEMSGSIZE = 10040u,
    LIVE_WSAEHOSTUNREACH = 10065u,
};

typedef struct LiveQueued {
    uint16_t port; /* network order */
    uint16_t size;
    uint8_t data[LIVE_GUEST_BYTES];
} LiveQueued;

typedef struct LiveGuestPacket {
    uint32_t virtual_ina;
    uint16_t port; /* network order */
    uint16_t size;
    uint8_t data[LIVE_GUEST_BYTES];
} LiveGuestPacket;

/* The log's metadata is kept apart from the payloads, so a scan for a frame's
   entries touches 3 KB, not the 300 KB of datagrams. */
typedef struct LiveLogEntry {
    uint32_t frame;
    uint32_t virtual_ina;
    uint16_t port;
    uint16_t size; /* 0: no datagram */
} LiveLogEntry;

typedef struct LiveVoicePacket {
    uint32_t virtual_ina;
    uint16_t size;
    uint64_t received_ms;
    uint8_t data[LIVE_VOICE_BYTES];
} LiveVoicePacket;

typedef struct LiveRollbackPacket {
    uint32_t virtual_ina;
    uint16_t port;
    uint16_t size;
    uint8_t data[RECOMP_NETPLAY_MAX_PACKET];
} LiveRollbackPacket;

/* One address of a QoS request. The probes go out as GUEST_QOS on the route
   the peer already uses for the game, so the answer measures that path. */
typedef struct LiveQosPeer {
    uint32_t virtual_ina;
    uint8_t state;    /* RecompLiveQosState */
    uint8_t sent;     /* probes sent, at most RECOMP_LIVE_QOS_PROBES */
    uint8_t received;
    uint8_t answered; /* a bit per probe sequence that came back */
    uint16_t rtt[RECOMP_LIVE_QOS_PROBES];
    uint64_t sent_ms[RECOMP_LIVE_QOS_PROBES];
    uint64_t next_ms;
    uint64_t path_ms;     /* a peer with no route is given up here */
    uint64_t deadline_ms; /* the window closes here once probing starts */
    bool started;
    bool paired;          /* a peer existed at the start: losing it is a no-reply */
    bool search;          /* never paired: probed through the matchmaker (MATCH_SEARCH_QOS) */
    uint16_t rtt_min_ms;
    uint16_t rtt_med_ms;
} LiveQosPeer;

typedef struct LiveQosRequest {
    bool used;
    uint16_t tag; /* matches a probe's answer to this request */
    uint16_t count;
    LiveQosPeer peers[RECOMP_LIVE_MAX_RESULTS];
} LiveQosRequest;

/* A peer slot: free, claimed by a datagram or a request for the player, or
   introduced by a LPEER. The route flags below are orthogonal to it: a relayed
   peer may also have set a direct path, which only the receive check uses. */
typedef enum PeerState {
    PEER_FREE,
    PEER_CLAIMED,
    PEER_INTRODUCED,
} PeerState;

/* One other player: where the matchmaker said it is, and how it answers. */
typedef struct LivePeer {
    PeerState state;
    uint32_t virtual_ina; /* network order */
    /* The public and LAN endpoints the matchmaker gave, IPv4 or IPv6, port 0
       when unknown. Punching sends to both until one answers. */
    RecompNetAddr address[2];
    /* The pair's token, which the matchmaker sends both players identically and
       their punches repeat. It is not a socket nonce: knowing it only proves
       membership of this pairing. */
    uint8_t token[8];
    bool relay;       /* our packets to it go through the matchmaker */
    bool relay_forced; /* matchmaker paired us with intro->relay (--relay-only): never probe direct */
    bool connected;   /* a token-checked punch set the direct path */
    RecompNetAddr address_now;
    uint64_t punch_start;
    uint64_t next_punch;
    uint64_t last_direct_ms; /* last verified direct packet, for relay-fallback grace */
    uint64_t last_ms; /* its last activity, for evicting the stalest peer */
    bool heard;       /* a checked packet came from it since its introduction */
    bool waiting;     /* the game sent to it since the last checked packet */
    uint64_t waiting_ms; /* the first of those sends */
    uint64_t heard_ms; /* that packet's time, or when the slot was claimed */
    uint64_t sent_ms;  /* the game's last datagram to it */
    uint64_t asked_ms; /* the last time this side asked the matchmaker for it */
    uint32_t sent_types[LIVE_LOG_TYPES]; /* game datagrams since the last log line */
    uint32_t got_types[LIVE_LOG_TYPES];
    bool quiet_said; /* the log said it went quiet, and nothing came since */
    bool opus;        /* it sent GUEST_VOICE: its game voice (type 7) is not ours to carry */
    uint64_t hello_ms; /* the next HELLO while it has not answered */
    uint64_t voice_hello_reply_ms; /* when we last answered its HELLO */
    uint16_t queue_head;
    uint16_t queue_count;
    LiveQueued queue[LIVE_PEER_QUEUE];
    /* The last lockstep batch, until it has gone out again. */
    uint64_t again_ms;
    uint16_t again_port;
    uint16_t again_size; /* 0 when none waits */
    uint8_t again[LIVE_LOCKSTEP_BYTES];
} LivePeer;

/* The matchmaker's name lookup. getaddrinfo blocks, for seconds on a slow
   resolver, and every request comes from the frame thread, so the lookup runs
   on a thread of its own. The transport may close while it runs, so the
   lookup belongs to both: whichever lets go of it second frees it. */
enum { LOOKUP_RUNNING, LOOKUP_FOUND, LOOKUP_FAILED, LOOKUP_DROPPED };
typedef struct LiveLookup {
    char host[256];
    RecompLiveResolver resolve;
    RecompNetAddr address; /* once the state is LOOKUP_FOUND */
#ifdef _WIN32
    volatile LONG state;
#else
    atomic_int state;
#endif
} LiveLookup;

static struct {
    bool started; /* recomp_live_transport_open ran; the socket waits for the first request */
    bool open; /* the socket is up and the server resolved */
    char server_host[256];
    uint16_t server_port;
    uint64_t retry_ms; /* when a lookup or socket that failed is tried again */
    LiveLookup *lookup; /* the server's name, being looked up */
    RecompNetplay net; /* the socket, its nonce, cookie and the relay framing */
    uint32_t last_error;
    uint32_t local_ina; /* this player's virtual address, once logged on */
    uint16_t guest_port; /* the game's bound port, network order */
    LivePeer peers[LIVE_PEERS];
    /* What waits for the guest's recvfrom. */
    uint16_t guest_head;
    uint16_t guest_count;
    LiveGuestPacket guest[LIVE_GUEST_QUEUE];
    /* What each session frame received the first time it ran; log_head counts
       the datagrams logged since the session began. */
    uint32_t log_head;
    uint32_t replay_frame;
    uint32_t replay_at;
    LiveLogEntry log[LIVE_RECV_LOG];
    uint8_t log_data[LIVE_RECV_LOG][LIVE_GUEST_BYTES];
    /* Matchmaker: the last request, sent again when a new cookie answers it. */
    uint8_t asked[MATCH_ASKED + LIVE_GUEST_BYTES];
    size_t asked_size;
    uint64_t asked_ms;
    RecompLiveServerHandler handler;
    RecompLiveGuestSendInterceptor guest_send_interceptor;
    /* The rollback session of a Live fight, and its opponent's datagrams. */
    bool rollback_bound;
    uint32_t rollback_ina;
    RecompNetplay *rollback_net;
    uint16_t rollback_head;
    uint16_t rollback_count;
    LiveRollbackPacket rollback[LIVE_ROLLBACK_QUEUE];
    /* QoS probes, one request per guest handle. clock_ms is the pump's now,
       which stamps each probe and its answer so a reply's RTT is the time
       between them even when a caller drives the pump with its own clock. */
    uint64_t clock_ms;
    uint16_t qos_tag;
    LiveQosRequest qos[RECOMP_LIVE_QOS_SLOTS];
    uint64_t log_ms; /* the last per-peer datagram line */
    /* Host voice: on when live_voice.c plays Opus, and what it has not read. */
    bool voice_opus;
    uint16_t voice_head;
    uint16_t voice_count;
    LiveVoicePacket voice[LIVE_VOICE_QUEUE];
} live;

/* A virtual address for the log. The peer table holds it as the matchmaker's
   network-order word the wire and the guest hold, first octet first in memory. */
static void ina_text(uint32_t virtual_ina, char out[16])
{
    uint8_t b[4];
    memcpy(b, &virtual_ina, sizeof b);
    snprintf(out, 16, "%u.%u.%u.%u", (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], (unsigned)b[3]);
}

static unsigned log_type(const uint8_t *data, size_t size)
{
    if (data == NULL || size < 3u || data[2] >= LIVE_LOG_TYPES - 1u) return LIVE_LOG_TYPES - 1u;
    return data[2];
}

size_t recomp_live_format_type_counts(char *out, size_t capacity, const uint32_t *counts, unsigned count)
{
    if (out == NULL || capacity == 0u) return 0u;
    out[0] = '\0';
    size_t at = 0u;
    for (unsigned i = 0u; i < count && at + 1u < capacity; ++i) {
        if (counts[i] == 0u) continue;
        char item[32];
        if (i + 1u == count) snprintf(item, sizeof item, "%s?x%u", at != 0u ? " " : "", counts[i]);
        else snprintf(item, sizeof item, "%s%ux%u", at != 0u ? " " : "", i, counts[i]);
        const int wrote = snprintf(out + at, capacity - at, "%s", item);
        if (wrote < 0) break;
        at += (size_t)wrote < capacity - at ? (size_t)wrote : capacity - at - 1u;
    }
    if (at == 0u) at = (size_t)snprintf(out, capacity, "none");
    return at < capacity ? at : capacity - 1u;
}

/* The session frame being run, or UINT32_MAX outside a Live fight. Replaying
   needs both: a frame run again after a rewind is not the socket's turn. */
static uint32_t session_frame(void)
{
    return recomp_live_rollback_active() ? recomp_live_rollback_frame() : UINT32_MAX;
}

static bool replaying(void)
{
    return recomp_live_rollback_active() && recomp_live_rollback_hidden();
}

static LivePeer *peer_find(uint32_t virtual_ina)
{
    for (unsigned i = 0u; i < LIVE_PEERS; ++i)
        if (live.peers[i].state != PEER_FREE && live.peers[i].virtual_ina == virtual_ina) return &live.peers[i];
    return NULL;
}

/* Datagrams from a peer that is gone are stale too. */
static void drop_rollback_from(uint32_t virtual_ina)
{
    uint16_t kept = 0u;
    for (uint16_t i = 0u; i < live.rollback_count; ++i) {
        const LiveRollbackPacket *slot = &live.rollback[(live.rollback_head + i) % LIVE_ROLLBACK_QUEUE];
        if (slot->virtual_ina == virtual_ina) continue;
        if (kept != i) live.rollback[(live.rollback_head + kept) % LIVE_ROLLBACK_QUEUE] = *slot;
        ++kept;
    }
    live.rollback_count = kept;
}

static void drop_voice_from(uint32_t virtual_ina)
{
    uint16_t kept = 0u;
    for (uint16_t i = 0u; i < live.voice_count; ++i) {
        const LiveVoicePacket *slot = &live.voice[(live.voice_head + i) % LIVE_VOICE_QUEUE];
        if (slot->virtual_ina == virtual_ina) continue;
        if (kept != i) live.voice[(live.voice_head + kept) % LIVE_VOICE_QUEUE] = *slot;
        ++kept;
    }
    live.voice_count = kept;
}

static void peer_clear(LivePeer *peer)
{
    const uint32_t virtual_ina = peer->virtual_ina;
    memset(peer, 0, sizeof *peer);
    drop_rollback_from(virtual_ina);
    drop_voice_from(virtual_ina);
}

/* Whether the game's own voice (type 7) to or from this peer gives way to the
   host's Opus voice, which both runners then carry instead. */
static bool peer_voice_replaced(const LivePeer *peer, const uint8_t *data, size_t size)
{
    return live.voice_opus && peer != NULL && peer->opus && size >= 3u && data[2] == 7u;
}

/* A slot for one player, or NULL when every slot holds a peer that must stay
   (the bound rollback session's). A full table evicts the least recently
   active peer, so a long run of matches does not exhaust it. An introduction
   the game did not ask for (keep_heard) never evicts a peer heard in the last
   LIVE_SILENT_MS, so strangers CONNECTing to a host cannot push out its
   opponent. */
static LivePeer *peer_claim(uint32_t virtual_ina, bool keep_heard)
{
    LivePeer *peer = peer_find(virtual_ina);
    if (peer != NULL) return peer;
    const uint64_t now = netplay_now_ms();
    LivePeer *free_slot = NULL, *stale = NULL;
    for (unsigned i = 0u; i < LIVE_PEERS; ++i) {
        if (live.peers[i].state == PEER_FREE) {
            free_slot = &live.peers[i];
            break;
        }
        if (live.rollback_bound && live.peers[i].virtual_ina == live.rollback_ina) continue;
        if (keep_heard && live.peers[i].heard && now < live.peers[i].heard_ms + LIVE_SILENT_MS) continue;
        if (stale == NULL || live.peers[i].last_ms < stale->last_ms) stale = &live.peers[i];
    }
    if (free_slot == NULL) {
        free_slot = stale;
        if (free_slot != NULL) {
            char old[16], incoming[16];
            ina_text(free_slot->virtual_ina, old);
            ina_text(virtual_ina, incoming);
            fprintf(stderr, "recomp live: forgot %s, the least active player, to make room for %s\n", old, incoming);
            peer_clear(free_slot);
        }
    }
    if (free_slot == NULL) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->state = PEER_CLAIMED;
    free_slot->virtual_ina = virtual_ina;
    free_slot->last_ms = now;
    free_slot->heard_ms = free_slot->last_ms;
    free_slot->asked_ms = free_slot->last_ms;
    return free_slot;
}

/* A packet that passed the token or path check: the peer is alive. */
static void peer_heard(LivePeer *peer)
{
    peer->last_ms = netplay_now_ms();
    peer->heard = true;
    peer->heard_ms = peer->last_ms;
    peer->waiting = false;
}

static void peer_ask(LivePeer *peer, uint64_t now)
{
    peer->asked_ms = now;
    const RecompLiveBackend *backend = recomp_live_backend();
    if (backend != NULL && backend->connect != NULL) backend->connect(backend->self, peer->virtual_ina);
}

/* A guest header's sender address is on the wire in network order, as the
   matchmaker writes it into LOGGED, LPEER and a relayed datagram. */
static void put_ina(uint8_t *at, uint32_t virtual_ina)
{
    memcpy(at, &virtual_ina, 4u);
}

/* Sends one guest datagram to one endpoint. */
static void send_wire(const RecompNetAddr *to, uint32_t virtual_ina, uint16_t guest_port, uint8_t kind,
    const uint8_t *data, size_t size)
{
    uint8_t packet[GUEST_HEADER + LIVE_GUEST_BYTES];
    if (size > LIVE_GUEST_BYTES) return;
    memcpy(packet, GUEST_MAGIC, sizeof GUEST_MAGIC);
    packet[4] = kind;
    put_ina(packet + 5u, virtual_ina);
    memcpy(packet + 9u, &guest_port, 2u);
    if (size != 0u) memcpy(packet + GUEST_HEADER, data, size);
    /* A full send buffer drops this datagram; the game repeats what matters. */
    netplay_send_raw(&live.net, to, packet, GUEST_HEADER + size);
}

/* A punch is the guest header plus the pair's token. Only its answer proves the
   path, and a token from another pairing cannot move it. */
static void send_punch(const RecompNetAddr *to, const uint8_t token[RECOMP_NETPLAY_TOKEN_BYTES], bool answer)
{
    uint8_t packet[GUEST_HEADER + RECOMP_NETPLAY_TOKEN_BYTES + 1u];
    memcpy(packet, GUEST_MAGIC, sizeof GUEST_MAGIC);
    packet[4] = GUEST_PUNCH;
    put_ina(packet + 5u, live.local_ina);
    memcpy(packet + 9u, &live.guest_port, 2u);
    memcpy(packet + GUEST_HEADER, token, RECOMP_NETPLAY_TOKEN_BYTES);
    packet[GUEST_HEADER + RECOMP_NETPLAY_TOKEN_BYTES] = 1u; /* sent only on an answer */
    netplay_send_raw(&live.net, to, packet, sizeof packet - (answer ? 0u : 1u));
}

/* Wraps one guest datagram or punch (kind) for the relay, naming the
   addressee: the server checks the pair CONNECT made, stamps the sender's real
   address and forwards it to that one peer. */
static void send_relay(uint32_t destination_ina, uint16_t guest_port, uint8_t kind, const uint8_t *data,
    size_t size)
{
    uint8_t packet[MATCH_ASKED + 4u + GUEST_HEADER + LIVE_GUEST_BYTES];
    static bool said_too_big;
    if (live.net.match.server.port == 0u) return;
    /* The server refuses a request longer than its cap, which leaves the guest
       datagram LIVE_RELAY_BYTES: a rollback packet of 1,185 bytes still fits.
       A send while relaying fails with WSAEMSGSIZE first; this is one queued
       before the relay began. */
    if (size > LIVE_RELAY_BYTES) {
        if (!said_too_big) fprintf(stderr, "recomp live: a %u-byte datagram is too big for the relay\n", (unsigned)size);
        said_too_big = true;
        return;
    }
    uint8_t *body = match_header(packet, MATCH_LIVE_RELAY, live.net.match.nonce, live.net.match.cookie);
    put_ina(body, destination_ina);
    body += 4u;
    memcpy(body, GUEST_MAGIC, sizeof GUEST_MAGIC);
    body[4] = kind;
    put_ina(body + 5u, live.local_ina);
    memcpy(body + 9u, &guest_port, 2u);
    if (size != 0u) memcpy(body + GUEST_HEADER, data, size);
    netplay_send_raw(&live.net, &live.net.match.server, packet,
        MATCH_ASKED + 4u + GUEST_HEADER + size);
}

static void peer_send_kind(LivePeer *peer, uint16_t port, uint8_t kind, const uint8_t *data, size_t size)
{
    if (peer == NULL || peer->state != PEER_INTRODUCED) return;
    /* Host voice is not activity: HELLOs to a runner without Opus never stop. */
    if (kind != GUEST_VOICE) peer->last_ms = netplay_now_ms();
    if (peer->relay) {
        send_relay(peer->virtual_ina, port, kind, data, size);
        return;
    }
    if (peer->connected) send_wire(&peer->address_now, live.local_ina, port, kind, data, size);
    /* No path yet: the callers queue, and the punch above opens one. */
}

static void peer_send(LivePeer *peer, uint16_t port, const uint8_t *data, size_t size)
{
    peer_send_kind(peer, port, GUEST_VERSION, data, size);
}

/* A lockstep batch, as recomp_live_game_datagram_ok shapes type 9: the id (8
   bytes), the batch, then 1-4 frames of 20-byte pads. A batch with its top bit
   set is the lockstep's start, stop or request for a batch, which the game
   repeats itself; a late second start could restart a lockstep that has
   ended. */
static bool lockstep_batch(const uint8_t *data, size_t size)
{
    return size >= 0xfu + 20u && size <= LIVE_LOCKSTEP_BYTES && data[2] == 9u &&
        (get32(data + 3u + 8u) & 0x80000000u) == 0u;
}

/* Sends the batch that waits again. A peer without a path by now loses it. */
static void peer_send_again(LivePeer *peer)
{
    if (peer->again_size == 0u) return;
    if (peer->state == PEER_INTRODUCED && (peer->relay || peer->connected)) {
        ++peer->sent_types[log_type(peer->again, peer->again_size)];
        peer_send(peer, peer->again_port, peer->again, peer->again_size);
    }
    peer->again_size = 0u;
}

static void peer_queue(LivePeer *peer, uint16_t port, const uint8_t *data, size_t size)
{
    if (peer == NULL || size > LIVE_GUEST_BYTES) return;
    peer->last_ms = netplay_now_ms();
    if (peer->queue_count == LIVE_PEER_QUEUE) { /* keep the newest, as a socket buffer would */
        peer->queue_head = (uint16_t)((peer->queue_head + 1u) % LIVE_PEER_QUEUE);
        --peer->queue_count;
    }
    LiveQueued *slot = &peer->queue[(peer->queue_head + peer->queue_count) % LIVE_PEER_QUEUE];
    slot->port = port;
    slot->size = (uint16_t)size;
    if (size != 0u) memcpy(slot->data, data, size);
    ++peer->queue_count;
}

static void peer_flush(LivePeer *peer)
{
    while (peer->queue_count != 0u) {
        const LiveQueued *slot = &peer->queue[peer->queue_head];
        peer_send(peer, slot->port, slot->data, slot->size);
        peer->queue_head = (uint16_t)((peer->queue_head + 1u) % LIVE_PEER_QUEUE);
        --peer->queue_count;
    }
}

static void peer_arm_upgrade(LivePeer *peer, uint64_t now, bool immediate)
{
    if (peer == NULL || peer->state != PEER_INTRODUCED || peer->relay_forced) return;
    peer->punch_start = now;
    peer->next_punch = immediate ? 0u : now + LIVE_UPGRADE_PUNCH_MS;
}

static void peer_relay_on(LivePeer *peer, const char *why, uint64_t now)
{
    if (peer->relay) return;
    peer->relay = true;
    /* A fallback mid-session gets a fresh fast direct-upgrade window. */
    peer_arm_upgrade(peer, now, false);
    fprintf(stderr, "recomp live: %s; relaying through the matchmaker\n", why);
    /* A relayed punch tells the other side to relay too; otherwise it may keep
       sending on a direct path this side never proved. */
    send_relay(peer->virtual_ina, live.guest_port, GUEST_PUNCH, peer->token, RECOMP_NETPLAY_TOKEN_BYTES);
    peer_flush(peer);
}

/* --- QoS probes ---
   A probe's body is the tag (u16, little endian), the entry in the guest's
   handle, the probe's sequence and a flags byte. A probe answers on the route
   it came by, echoing those bytes; the sender times the round trip from the
   pump's clock. The body never reaches the game. */

static void qos_finish(LiveQosPeer *entry, uint8_t state)
{
    entry->state = state;
    if (state == RECOMP_LIVE_QOS_ANSWERED) {
        uint16_t sorted[RECOMP_LIVE_QOS_PROBES];
        const unsigned count = entry->received;
        memcpy(sorted, entry->rtt, count * sizeof *sorted);
        for (unsigned i = 1u; i < count; ++i) { /* a handful: insertion sort */
            const uint16_t value = sorted[i];
            unsigned j = i;
            while (j != 0u && sorted[j - 1u] > value) {
                sorted[j] = sorted[j - 1u];
                --j;
            }
            sorted[j] = value;
        }
        entry->rtt_min_ms = sorted[0];
        entry->rtt_med_ms = sorted[count / 2u];
    } else if (state == RECOMP_LIVE_QOS_FALLBACK) {
        entry->rtt_min_ms = entry->rtt_med_ms = LIVE_QOS_FALLBACK_RTT_MS;
    } else if (state == RECOMP_LIVE_QOS_NO_REPLY) {
        entry->rtt_min_ms = entry->rtt_med_ms = LIVE_QOS_NO_REPLY_RTT_MS;
    }
}

/* An answer finds its request by the tag it echoes, then the entry by its
   index, and only from the player that entry names. */
static void qos_record_reply(uint32_t virtual_ina, const uint8_t *body)
{
    const uint16_t tag = (uint16_t)(body[0] | (uint16_t)body[1] << 8);
    const unsigned index = body[2];
    const unsigned sequence = body[3];
    for (unsigned i = 0u; i < RECOMP_LIVE_QOS_SLOTS; ++i) {
        LiveQosRequest *request = &live.qos[i];
        if (!request->used || request->tag != tag || index >= request->count) continue;
        LiveQosPeer *entry = &request->peers[index];
        if (entry->virtual_ina != virtual_ina || entry->state != RECOMP_LIVE_QOS_PENDING) return;
        if (sequence >= RECOMP_LIVE_QOS_PROBES || sequence >= entry->sent ||
            (entry->answered & (1u << sequence)) != 0u)
            return;
        entry->answered |= (uint8_t)(1u << sequence);
        uint64_t rtt = live.clock_ms > entry->sent_ms[sequence] ? live.clock_ms - entry->sent_ms[sequence] : 0u;
        if (rtt < 1u) rtt = 1u;
        if (rtt > LIVE_QOS_RTT_MAX_MS) rtt = LIVE_QOS_RTT_MAX_MS;
        entry->rtt[entry->received++] = (uint16_t)rtt;
        return;
    }
}

/* A probe is answered on the path it arrived by; an old runner never sends
   one and never answers. */
static void qos_packet(LivePeer *peer, const uint8_t *body)
{
    if ((body[4] & 1u) == 0u) {
        uint8_t reply[LIVE_QOS_BODY_BYTES];
        memcpy(reply, body, sizeof reply);
        reply[4] |= 1u;
        peer_send_kind(peer, live.guest_port, GUEST_QOS, reply, sizeof reply);
        return;
    }
    qos_record_reply(peer->virtual_ina, body);
}

/* A QoS body to a player this runner has no route to, through the matchmaker,
   which forwards it with our virtual address and never says either endpoint. */
static void send_search_qos(uint32_t virtual_ina, const uint8_t *body)
{
    uint8_t packet[MATCH_ASKED + 4u + LIVE_QOS_BODY_BYTES];
    uint8_t *at = match_header(packet, MATCH_SEARCH_QOS, live.net.match.nonce, live.net.match.cookie);
    put_ina(at, virtual_ina);
    memcpy(at + 4u, body, LIVE_QOS_BODY_BYTES);
    netplay_send_raw(&live.net, &live.net.match.server, packet, sizeof packet);
}

/* The matchmaker's MATCH_SEARCH_QOS: the other player's virtual address, then
   the body. A searcher's probe is answered the same way, except in a fight,
   whose link is left to the rollback; an answer is one of our probes'. */
static void search_qos_packet(const uint8_t *at)
{
    uint32_t virtual_ina;
    memcpy(&virtual_ina, at, 4u);
    const uint8_t *body = at + 4u;
    if (virtual_ina == 0u) return;
    if ((body[4] & 1u) == 0u) {
        if (live.rollback_bound) return;
        uint8_t reply[LIVE_QOS_BODY_BYTES];
        memcpy(reply, body, sizeof reply);
        reply[4] |= 1u;
        send_search_qos(virtual_ina, reply);
        return;
    }
    qos_record_reply(virtual_ina, body);
}

/* The first datagram to an address without a route asks the backend to pair
   us (CONNECT); the matchmaker then sends the other player's
   LPEER, which recomp_live_transport_peer takes. */
static LivePeer *peer_for_send(uint32_t virtual_ina)
{
    LivePeer *peer = peer_find(virtual_ina);
    if (peer != NULL) return peer;
    peer = peer_claim(virtual_ina, false);
    if (peer == NULL) return NULL;
    peer_ask(peer, peer->last_ms);
    return peer;
}

/* One datagram for the guest's next recvfrom, as peer_packet accepted it. */
static void queue_guest(uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size)
{
    if (size > LIVE_GUEST_BYTES) return;
    /* In a session the rollback replaces the game's lockstep, and a type-9
       lockstep datagram would reset its batch and stall state on whichever
       frame it arrived, so the guest never sees one. */
    if (session_frame() != UINT32_MAX && size > 2u && data[2] == 9u) return;
    /* Count here, not when the guest reads it: the queue also holds packets the
       guest drops unread or never reads. */
    LivePeer *peer = peer_find(virtual_ina);
    if (peer != NULL) ++peer->got_types[log_type(data, size)];
    if (live.guest_count == LIVE_GUEST_QUEUE) {
        live.guest_head = (uint16_t)((live.guest_head + 1u) % LIVE_GUEST_QUEUE);
        --live.guest_count;
    }
    LiveGuestPacket *slot = &live.guest[(live.guest_head + live.guest_count) % LIVE_GUEST_QUEUE];
    slot->virtual_ina = virtual_ina;
    slot->port = port;
    slot->size = (uint16_t)size;
    if (size != 0u) memcpy(slot->data, data, size);
    ++live.guest_count;
}

static bool rollback_packet(const uint8_t *data, size_t size)
{
    if (size < 4u) return false;
    const uint32_t magic = get32(data);
    return magic == MAGIC || magic == GOODBYE_MAGIC || magic == ENDED_MAGIC || magic == SPANS_MAGIC;
}

static void queue_rollback(uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size)
{
    if (size > RECOMP_NETPLAY_MAX_PACKET) return;
    if (live.rollback_count == LIVE_ROLLBACK_QUEUE) {
        live.rollback_head = (uint16_t)((live.rollback_head + 1u) % LIVE_ROLLBACK_QUEUE);
        --live.rollback_count;
    }
    LiveRollbackPacket *slot = &live.rollback[(live.rollback_head + live.rollback_count) % LIVE_ROLLBACK_QUEUE];
    slot->virtual_ina = virtual_ina;
    slot->port = port;
    slot->size = (uint16_t)size;
    memcpy(slot->data, data, size);
    ++live.rollback_count;
}

/* Whether a direct packet came from one of the matchmaker's introduced
   endpoints for this peer. Used to guard relay-to-direct upgrades and avoid
   duplicate probes. */
static bool is_introduced_endpoint(const LivePeer *peer, const RecompNetAddr *from)
{
    if (from == NULL || from->port == 0u) return false;
    for (unsigned i = 0u; i < 2u; ++i)
        if (peer->address[i].port != 0u && recomp_net_addr_equal(&peer->address[i], from)) return true;
    return false;
}

/* Whether a direct packet came by the path a checked punch set. */
static bool on_path(const LivePeer *peer, const RecompNetAddr *from)
{
    return from != NULL && peer->connected && recomp_net_addr_equal(&peer->address_now, from);
}

/* Whether a peer has no active direct path (never proved one, or no verified
   direct packet within LIVE_DIRECT_GRACE_MS before peer->last_ms). */
static bool direct_stale(const LivePeer *peer)
{
    return !peer->connected || peer->last_ms > peer->last_direct_ms + LIVE_DIRECT_GRACE_MS;
}

/* One guest datagram, from a direct source when from is set, or unwrapped from
   the server's relay when relayed. The header names the sender, but only a
   LPEER introduction grants it a slot: a datagram for an unknown address is
   dropped, and the sender, which keeps punching, gets a slot when the
   matchmaker introduces it.

   A punch is its own kind, with the pair's token as its body. It is the only
   datagram that may set or move the direct path, and it is accepted from any
   source, so a NAT rebinding still finds its way; it never reaches the game.
   Every game datagram on the direct path must come from that path; a relayed
   one is server-stamped and trusted for an introduced peer. */
static void peer_packet(const uint8_t *raw, size_t size, const RecompNetAddr *from, bool relayed)
{
    if (size < GUEST_HEADER || memcmp(raw, GUEST_MAGIC, sizeof GUEST_MAGIC) != 0 ||
        (raw[4] != GUEST_VERSION && raw[4] != GUEST_PUNCH && raw[4] != GUEST_QOS && raw[4] != GUEST_VOICE))
        return;
    uint32_t virtual_ina;
    memcpy(&virtual_ina, raw + 5u, 4u);
    uint16_t port;
    memcpy(&port, raw + 9u, 2u);
    if (virtual_ina == 0u || virtual_ina == live.local_ina) return;
    LivePeer *peer = peer_find(virtual_ina);
    if (peer == NULL || peer->state != PEER_INTRODUCED) return;
    const uint8_t *payload = raw + GUEST_HEADER;
    const size_t payload_size = size - GUEST_HEADER;
    if (raw[4] == GUEST_VOICE) {
        /* Host audio only: it needs the path or the relay like a game
           datagram, but proves nothing about the route and keeps no peer alive. */
        if (!live.voice_opus || payload_size < GUEST_VOICE_HEAD || payload_size > LIVE_VOICE_BYTES ||
            payload[0] != 1u || (!relayed && !on_path(peer, from)))
            return;
        /* Version 1, sequence 0 is a HELLO and asks for an answer; sequence 1 is
           that answer and never gets one, so two runners cannot echo. A peer
           that already is Opus asks again only after a restart, so its HELLOs
           are answered at most once per LIVE_VOICE_HELLO_MS. */
        const bool hello = payload_size == GUEST_VOICE_HEAD && payload[1] == 0u && payload[2] == 0u;
        const uint64_t now = netplay_now_ms();
        bool answer = false;
        if (!peer->opus) {
            /* Answer the first HELLO or frame at once: the peer, which may have
               sent its own first, stops asking only when it hears us. */
            peer->opus = true;
            answer = hello || payload_size > GUEST_VOICE_HEAD;
        } else if (hello && (peer->voice_hello_reply_ms == 0u ||
            now - peer->voice_hello_reply_ms >= LIVE_VOICE_HELLO_MS)) {
            answer = true;
        }
        if (answer) {
            static const uint8_t reply[GUEST_VOICE_HEAD] = {1u, 0u, 1u};
            peer->voice_hello_reply_ms = now;
            peer_send_kind(peer, live.guest_port, GUEST_VOICE, reply, sizeof reply);
        }
        if (payload_size == GUEST_VOICE_HEAD) return; /* a HELLO */
        if (live.voice_count == LIVE_VOICE_QUEUE) {
            live.voice_head = (uint16_t)((live.voice_head + 1u) % LIVE_VOICE_QUEUE);
            --live.voice_count;
        }
        LiveVoicePacket *slot = &live.voice[(live.voice_head + live.voice_count) % LIVE_VOICE_QUEUE];
        slot->virtual_ina = virtual_ina;
        slot->size = (uint16_t)payload_size;
        slot->received_ms = netplay_now_ms();
        memcpy(slot->data, payload, payload_size);
        ++live.voice_count;
        return;
    }
    if (raw[4] == GUEST_QOS) {
        /* A probe needs the path a punch made, or the server's relay; like a
           game datagram, it must not come from anywhere else. */
        if (payload_size != LIVE_QOS_BODY_BYTES) return;
        if (relayed) {
            peer_heard(peer);
            if (direct_stale(peer)) peer_relay_on(peer, "the other player relays", peer->last_ms);
        } else if (!on_path(peer, from)) {
            return;
        } else {
            peer_heard(peer);
            peer->last_direct_ms = peer->last_ms;
        }
        qos_packet(peer, payload);
        return;
    }
    if (raw[4] == GUEST_PUNCH) {
        if (relayed) {
            /* The relayed punch a switch to the relay sends. The server
               vouches for the sender, so its token need not match: it may be
               a re-pairing whose LPEER this side has not got yet. */
            peer_heard(peer);
            if (direct_stale(peer)) peer_relay_on(peer, "the other player relays", peer->last_ms);
            return;
        }
        if (peer->relay_forced) return;
        const bool answer = payload_size == RECOMP_NETPLAY_TOKEN_BYTES + 1u &&
            payload[RECOMP_NETPLAY_TOKEN_BYTES] == 1u;
        if ((payload_size != RECOMP_NETPLAY_TOKEN_BYTES && !answer) ||
            memcmp(payload, peer->token, RECOMP_NETPLAY_TOKEN_BYTES) != 0)
            return; /* another pairing's punch proves nothing */
        /* A relayed peer only upgrades to a matchmaker-introduced endpoint or
           its already-authenticated direct path (e.g. after a NAT rebind). */
        const bool known_direct = on_path(peer, from);
        if (peer->relay && !is_introduced_endpoint(peer, from) && !known_direct) return;
        /* It is this pairing's: only now is the peer seen to be alive. */
        peer_heard(peer);
        peer->last_direct_ms = peer->last_ms;
        /* Answer a punch, not an answer: the other side may have been
           introduced after its own punches arrived here and were dropped. */
        if (!answer && from != NULL) send_punch(from, peer->token, true);
        if (from != NULL && (!on_path(peer, from) || (peer->relay && !peer->relay_forced))) {
            if (peer->relay && !peer->relay_forced) {
                peer->relay = false;
                fprintf(stderr, "recomp live: upgraded to direct path\n");
            } else if (!peer->connected) {
                fprintf(stderr, "recomp live: reached the other player directly\n");
            }
            peer->connected = true;
            peer->address_now = *from;
        }
        return;
    }
    if (payload_size == 0u) return; /* an empty game datagram carries nothing */
    if (relayed) {
        peer_heard(peer);
        if (direct_stale(peer)) peer_relay_on(peer, "the other player relays", peer->last_ms);
    } else if (!on_path(peer, from)) {
        return; /* not the path a checked punch made */
    } else {
        peer_heard(peer); /* activity on the peer's own path */
        peer->last_direct_ms = peer->last_ms;
    }
    /* A session's packets belong to the bound session, and to no one else: a goodbye
       can arrive just after one side ended and unbound, and the game must not read it
       as one of its own datagrams. */
    if (rollback_packet(payload, payload_size)) {
        if (live.rollback_bound && virtual_ina == live.rollback_ina)
            queue_rollback(virtual_ina, port, payload, payload_size);
        return;
    }
    if (peer_voice_replaced(peer, payload, payload_size)) return; /* its Opus voice plays instead */
    queue_guest(virtual_ina, port, payload, payload_size);
}

/* The matchmaker's answer: a cookie to store and use again, a relayed packet
   from a peer, or one for the Live client (live_client.c) to decode. */
static void server_packet(const uint8_t *raw, size_t size)
{
    if (size < MATCH_HEADER + RECOMP_NETPLAY_TOKEN_BYTES || memcmp(raw, MATCH_MAGIC, sizeof MATCH_MAGIC) != 0 ||
        raw[4] != MATCH_VERSION)
        return;
    /* Anyone can send from the server's address; only the server knows this
       socket's nonce, so a forged answer is dropped. */
    if (memcmp(raw + MATCH_HEADER, live.net.match.nonce, RECOMP_NETPLAY_TOKEN_BYTES) != 0) return;
    if (raw[5] == MATCH_COOKIE) {
        if (size != MATCH_ASKED) return;
        memcpy(live.net.match.cookie, raw + MATCH_BODY, RECOMP_NETPLAY_TOKEN_BYTES);
        /* The server dropped a recent request for want of this cookie, or took
           it and sent a newer one; say the last request again with it. */
        if (live.asked_size != 0u && netplay_now_ms() - live.asked_ms < 2000u) {
            uint8_t again[sizeof live.asked];
            memcpy(again, live.asked, live.asked_size);
            memcpy(again + MATCH_HEADER, live.net.match.nonce, RECOMP_NETPLAY_TOKEN_BYTES);
            memcpy(again + MATCH_BODY, live.net.match.cookie, RECOMP_NETPLAY_TOKEN_BYTES);
            netplay_send_raw(&live.net, &live.net.match.server, again,
                live.asked_size);
        }
        live.asked_size = 0u; /* once */
        return;
    }
    if (raw[5] == MATCH_RELAY) {
        /* The server forwards header, the destination's nonce, then the guest
           datagram: the cookie is a request field, so the body starts at
           MATCH_BODY. */
        if (size > MATCH_BODY) peer_packet(raw + MATCH_BODY, size - MATCH_BODY, NULL, true);
        return;
    }
    if (raw[5] == MATCH_SEARCH_QOS) {
        /* Like a relay, the body follows the nonce. */
        if (size == MATCH_BODY + 4u + LIVE_QOS_BODY_BYTES) search_qos_packet(raw + MATCH_BODY);
        return;
    }
    if (live.handler != NULL) live.handler(raw, size);
}

static void receive_all(void)
{
    /* Room for a relayed datagram, the largest thing the server forwards. */
    uint8_t raw[MATCH_ASKED + GUEST_HEADER + LIVE_GUEST_BYTES + 64u];
    for (;;) {
        struct sockaddr_storage source;
        SocketLength from_size = sizeof source;
        const int size = (int)recvfrom((SOCKET)live.net.socket, (char *)raw, (int)sizeof raw, 0,
            (struct sockaddr *)&source, &from_size);
        if (size < 0) {
#ifdef _WIN32
            /* Windows reports an earlier send's ICMP port-unreachable as a
               failed receive, and a too-long datagram as a failure. */
            if (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE) continue;
#endif
            break;
        }
        RecompNetAddr from;
        if (!netplay_addr_from_sockaddr((const struct sockaddr *)&source, &from)) continue;
        if (live.net.match.server.port != 0u && recomp_net_addr_equal(&from, &live.net.match.server)) {
            server_packet(raw, (size_t)size);
            continue;
        }
        peer_packet(raw, (size_t)size, &from, false);
    }
}

/* Discards datagrams already queued on the non-blocking UDP socket without
   dispatching them, so logoff never re-enters receive_all() or leaves stale
   pre-logoff peer/LPEER datagrams behind for a fast relogon. */
static void discard_socket(void)
{
    if (!live.open) return;
    uint8_t raw[MATCH_ASKED + GUEST_HEADER + LIVE_GUEST_BYTES + 64u];
    for (unsigned i = 0u; i < 256u; ++i) {
        const int size = (int)recvfrom((SOCKET)live.net.socket, (char *)raw, (int)sizeof raw, 0, NULL, NULL);
        if (size < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE) continue;
#endif
            break;
        }
    }
}

static void peer_send_upgrade_punches(const LivePeer *peer)
{
    if (live.local_ina == 0u) return;
    for (unsigned i = 0u; i < 2u; ++i)
        if (peer->address[i].port != 0u) send_punch(&peer->address[i], peer->token, false);
    /* Also probe a previously authenticated NAT-rebound endpoint if distinct from LPEER. */
    if (peer->connected && peer->address_now.port != 0u && !is_introduced_endpoint(peer, &peer->address_now))
        send_punch(&peer->address_now, peer->token, false);
}

static bool peer_relay_active(const LivePeer *peer, uint64_t now)
{
    return (live.rollback_bound && peer->virtual_ina == live.rollback_ina) ||
        (peer->heard && now <= peer->heard_ms + LIVE_UPGRADE_WINDOW_MS) ||
        (peer->sent_ms != 0u && now <= peer->sent_ms + LIVE_UPGRADE_WINDOW_MS);
}

/* Punching, the relay fallback after 1.5 s, the slow background punches a relayed
   peer sends to move back to a direct path, and the datagrams that waited for a
   path. */
static void peer_tick(LivePeer *peer, uint64_t now)
{
    if (now >= peer->again_ms) peer_send_again(peer);
    /* The game sent and nothing checked has come back for LIVE_SILENT_MS: the
       other player may have restarted elsewhere, or an introduction was lost.
       Ask again, at most that often and only while the game still sends; a
       changed LPEER resets the route, the same one changes nothing, and the
       path in use stays until then. A quiet peer the game is not sending to is
       never asked for. */
    if (peer->waiting && now > peer->waiting_ms + LIVE_SILENT_MS && peer->sent_ms >= peer->asked_ms &&
        now > peer->asked_ms + LIVE_SILENT_MS)
        peer_ask(peer, now);
    if (peer->state != PEER_INTRODUCED) return;
    /* Until the other runner answers in kind it may be one without Opus voice,
       and the game's own voice keeps going to it. */
    if (live.voice_opus && !peer->opus && (peer->relay || peer->connected) && now >= peer->hello_ms) {
        static const uint8_t hello[GUEST_VOICE_HEAD] = {1u, 0u, 0u};
        peer->hello_ms = now + LIVE_VOICE_HELLO_MS;
        peer_send_kind(peer, live.guest_port, GUEST_VOICE, hello, sizeof hello);
    }
    if (peer->connected && !peer->relay) {
        peer_flush(peer);
        return;
    }
    if (peer->relay) {
        peer_flush(peer);
        /* A relay-only peer never probes direct; a relayed one probes fast for
           LIVE_UPGRADE_WINDOW_MS and then slowly while traffic still flows or a
           rollback session is bound. */
        const bool has_endpoint = peer->address[0].port != 0u || peer->address[1].port != 0u ||
            (peer->connected && peer->address_now.port != 0u);
        if (!peer->relay_forced && has_endpoint && now >= peer->next_punch) {
            const bool in_fast_window = now <= peer->punch_start + LIVE_UPGRADE_WINDOW_MS;
            if (in_fast_window || peer_relay_active(peer, now)) {
                peer->next_punch = now + (in_fast_window ? LIVE_UPGRADE_PUNCH_MS : LIVE_UPGRADE_SLOW_PUNCH_MS);
                peer_send_upgrade_punches(peer);
            }
        }
        return;
    }
    if (peer->address[0].port == 0u && peer->address[1].port == 0u) {
        peer_relay_on(peer, "matched without endpoints", now);
        return;
    }
    if (now > peer->punch_start + LIVE_PUNCH_GIVE_UP_MS) {
        peer_relay_on(peer, "no direct path after 1.5 s", now);
        return;
    }
    if (now < peer->next_punch) return;
    peer->next_punch = now + LIVE_PUNCH_MS;
    /* Sending first opens this side's router for the answer. The punch carries
       the pair's token, so the peer takes only a punch from this pairing as its
       path, and the game datagrams that waited go out once it answers. */
    for (unsigned i = 0u; i < 2u; ++i)
        if (peer->address[i].port != 0u) send_punch(&peer->address[i], peer->token, false);
}

/* Sends this request's next probe, at most one per pump so a late frame
   cannot make the probes a burst. */
static void qos_probe(LiveQosRequest *request, LiveQosPeer *entry, LivePeer *peer, unsigned index, uint64_t now)
{
    uint8_t body[LIVE_QOS_BODY_BYTES];
    const unsigned sequence = entry->sent;
    body[0] = (uint8_t)request->tag;
    body[1] = (uint8_t)(request->tag >> 8);
    body[2] = (uint8_t)index;
    body[3] = (uint8_t)sequence;
    body[4] = 0u; /* a probe, not an answer */
    entry->sent_ms[sequence] = now;
    ++entry->sent;
    entry->next_ms = now + LIVE_QOS_PROBE_MS;
    if (entry->search) send_search_qos(entry->virtual_ina, body);
    else peer_send_kind(peer, live.guest_port, GUEST_QOS, body, sizeof body);
}

/* Advances every pending entry: waits for a route, sends the probes, and
   settles an entry once all were sent and two came back or the window shut. */
static void qos_tick(uint64_t now)
{
    for (unsigned i = 0u; i < RECOMP_LIVE_QOS_SLOTS; ++i) {
        LiveQosRequest *request = &live.qos[i];
        if (!request->used) continue;
        for (unsigned e = 0u; e < request->count; ++e) {
            LiveQosPeer *entry = &request->peers[e];
            if (entry->state != RECOMP_LIVE_QOS_PENDING) continue;
            /* A zero address is a caller's placeholder (the local slot); it
               keeps the shipped figure rather than a no-reply entry. */
            if (entry->virtual_ina == 0u) {
                qos_finish(entry, RECOMP_LIVE_QOS_FALLBACK);
                continue;
            }
            LivePeer *peer = peer_find(entry->virtual_ina);
            const bool path = peer != NULL && peer->state == PEER_INTRODUCED && (peer->relay || peer->connected);
            if (!entry->started && peer == NULL) {
                /* A peer forgotten since the start has left. One never paired
                   with this runner is a search result: it is probed through the
                   matchmaker, and one that does not answer (an older runner)
                   keeps the shipped figure, since empty bars on every listed
                   host would read as a bad line, not an unknown one. */
                if (entry->paired) {
                    qos_finish(entry, RECOMP_LIVE_QOS_NO_REPLY);
                    continue;
                }
                entry->search = true;
                entry->started = true;
                entry->next_ms = now;
                entry->deadline_ms = now + LIVE_QOS_WINDOW_MS;
            }
            if (!entry->started) {
                if (peer->state == PEER_INTRODUCED) entry->paired = true; /* its LPEER may arrive after the start */
                if (entry->path_ms == 0u) entry->path_ms = now + LIVE_QOS_PATH_MS;
                if (path) {
                    entry->started = true;
                    entry->next_ms = now;
                    entry->deadline_ms = now + LIVE_QOS_WINDOW_MS;
                } else if (now >= entry->path_ms) {
                    qos_finish(entry, RECOMP_LIVE_QOS_FALLBACK);
                    continue;
                } else {
                    continue; /* still punching, or waiting for the relay */
                }
            }
            if (entry->sent < RECOMP_LIVE_QOS_PROBES) {
                /* A fight's rollback traffic has the link to itself; the game
                   asks for QoS before the session starts. */
                if (live.rollback_bound) {
                    qos_finish(entry, RECOMP_LIVE_QOS_FALLBACK);
                    continue;
                }
                if (peer == NULL && !entry->search) { /* forgotten mid-request: nothing to probe */
                    qos_finish(entry, RECOMP_LIVE_QOS_NO_REPLY);
                    continue;
                }
                if (now < entry->deadline_ms) {
                    if (now >= entry->next_ms) qos_probe(request, entry, peer, e, now);
                    continue;
                }
                /* A frame stalled past the window: settle on the replies in. */
            } else if (peer == NULL && !entry->search && entry->received < LIVE_QOS_MIN_REPLIES) {
                qos_finish(entry, RECOMP_LIVE_QOS_NO_REPLY); /* left after the last probe */
                continue;
            }
            /* Every probe answered: the counts are final. Otherwise wait for
               the window to pass, so a slow last answer is not counted as
               loss, and even then one answer is not a median. */
            if (entry->sent == RECOMP_LIVE_QOS_PROBES && entry->received == entry->sent) {
                qos_finish(entry, RECOMP_LIVE_QOS_ANSWERED);
            } else if (now >= entry->deadline_ms) {
                qos_finish(entry, entry->received >= LIVE_QOS_MIN_REPLIES ? RECOMP_LIVE_QOS_ANSWERED
                                                                          : RECOMP_LIVE_QOS_FALLBACK);
            }
        }
    }
}

/* Every LIVE_LOG_MS: each peer's game datagrams by type both ways, or once
   that a peer has gone quiet (not while a rollback session carries the fight). */
static void log_peers(uint64_t now)
{
    if (live.log_ms == 0u) live.log_ms = now;
    if (now < live.log_ms + LIVE_LOG_MS) return;
    live.log_ms = now;
    for (unsigned i = 0u; i < LIVE_PEERS; ++i) {
        LivePeer *peer = &live.peers[i];
        if (peer->state == PEER_FREE) continue;
        char ina[16], heard[32];
        ina_text(peer->virtual_ina, ina);
        /* A packet heard after the pump's clock read is newer than now. */
        const uint64_t ago = peer->heard_ms < now ? now - peer->heard_ms : 0u;
        if (peer->heard) snprintf(heard, sizeof heard, "heard %.1f s ago", (double)ago / 1000.0);
        else snprintf(heard, sizeof heard, "not heard since introduction");
        const char *path = peer->relay ? "relay" : peer->connected ? "direct" : "no path";
        uint32_t traffic = 0u;
        for (unsigned t = 0u; t < LIVE_LOG_TYPES; ++t) traffic += peer->sent_types[t] + peer->got_types[t];
        if (traffic != 0u) {
            char sent[256], got[256];
            recomp_live_format_type_counts(sent, sizeof sent, peer->sent_types, LIVE_LOG_TYPES);
            recomp_live_format_type_counts(got, sizeof got, peer->got_types, LIVE_LOG_TYPES);
            fprintf(stderr, "recomp live: %s, game datagrams in %u s: sent %s; got %s (%s, %s)\n", ina,
                (unsigned)(LIVE_LOG_MS / 1000u), sent, got, path, heard);
            memset(peer->sent_types, 0, sizeof peer->sent_types);
            memset(peer->got_types, 0, sizeof peer->got_types);
            peer->quiet_said = false;
        } else if (!peer->quiet_said && !(live.rollback_bound && peer->virtual_ina == live.rollback_ina)) {
            fprintf(stderr, "recomp live: %s, no game datagrams either way in %u s (%s, %s)\n", ina,
                (unsigned)(LIVE_LOG_MS / 1000u), path, heard);
            peer->quiet_said = true;
        }
    }
}

bool recomp_live_transport_qos_start(unsigned slot, const uint32_t *virtual_inas, uint32_t count)
{
    /* Only the pump advances a request, and it runs while the socket is up;
       a closed transport keeps the shipped figure instead of pending forever. */
    if (!live.open || slot >= RECOMP_LIVE_QOS_SLOTS || count > RECOMP_LIVE_MAX_RESULTS ||
        (count != 0u && virtual_inas == NULL))
        return false;
    LiveQosRequest *request = &live.qos[slot];
    memset(request, 0, sizeof *request);
    /* A tag only has to tell this request's answers from another's while both
       are in flight, so skip any tag an active request already holds. */
    for (;;) {
        ++live.qos_tag;
        if (live.qos_tag == 0u) continue;
        bool taken = false;
        for (unsigned i = 0u; i < RECOMP_LIVE_QOS_SLOTS; ++i)
            taken = taken || (live.qos[i].used && live.qos[i].tag == live.qos_tag);
        if (!taken) break;
    }
    request->tag = live.qos_tag;
    request->count = (uint16_t)count;
    request->used = true;
    for (unsigned i = 0u; i < count; ++i) {
        request->peers[i].virtual_ina = virtual_inas[i];
        request->peers[i].state = RECOMP_LIVE_QOS_PENDING;
        /* A slot claimed only because the game sent to it has not paired yet. */
        const LivePeer *known = virtual_inas[i] != 0u ? peer_find(virtual_inas[i]) : NULL;
        request->peers[i].paired = known != NULL && known->state == PEER_INTRODUCED;
    }
    return true;
}

uint32_t recomp_live_transport_qos_results(unsigned slot, RecompLiveQosEntry *out, uint32_t capacity, bool *done)
{
    if (done != NULL) *done = true;
    if (slot >= RECOMP_LIVE_QOS_SLOTS || out == NULL) return 0u;
    const LiveQosRequest *request = &live.qos[slot];
    if (!request->used) return 0u;
    const uint32_t count = request->count < capacity ? request->count : capacity;
    bool settled = true;
    for (unsigned i = 0u; i < request->count; ++i) {
        const LiveQosPeer *entry = &request->peers[i];
        if (entry->state == RECOMP_LIVE_QOS_PENDING) settled = false;
        if (i >= count) continue;
        out[i].rtt_min_ms = entry->rtt_min_ms;
        out[i].rtt_med_ms = entry->rtt_med_ms;
        out[i].probes_sent = entry->sent;
        out[i].probes_received = entry->received;
        out[i].state = entry->state;
    }
    if (done != NULL) *done = settled;
    return count;
}

void recomp_live_transport_qos_stop(unsigned slot)
{
    if (slot < RECOMP_LIVE_QOS_SLOTS) memset(&live.qos[slot], 0, sizeof live.qos[slot]);
}

void recomp_live_transport_pump(uint64_t now_ms)
{
    if (!live.open) return;
    live.clock_ms = now_ms;
    receive_all();
    for (unsigned i = 0u; i < LIVE_PEERS; ++i)
        if (live.peers[i].state != PEER_FREE) peer_tick(&live.peers[i], now_ms);
    qos_tick(now_ms);
    log_peers(now_ms);
}

bool recomp_live_transport_open(const char *server_host, uint16_t server_port)
{
    /* The matchmaker handler and this player's virtual address are the
       caller's settings, not socket state: a caller may register them before
       it opens, so opening keeps them. */
    const RecompLiveServerHandler handler = live.handler;
    const RecompLiveGuestSendInterceptor interceptor = live.guest_send_interceptor;
    const uint32_t local_ina = live.local_ina;
    const bool voice_opus = live.voice_opus;
    recomp_live_transport_close();
    live.handler = handler;
    live.guest_send_interceptor = interceptor;
    live.local_ina = local_ina;
    live.voice_opus = voice_opus;
    if (server_host == NULL || server_port == 0u || strlen(server_host) >= sizeof live.server_host) return false;
    memcpy(live.server_host, server_host, strlen(server_host) + 1u);
    live.server_port = server_port;
    live.started = true;
    live.guest_port = htons(LIVE_GUEST_PORT);
    live.replay_frame = UINT32_MAX;
    return true;
}

static RecompLiveResolver resolver = recomp_netplay_resolve_addr;

void recomp_live_transport_set_resolver(RecompLiveResolver replacement)
{
    resolver = replacement != NULL ? replacement : recomp_netplay_resolve_addr;
}

/* Moves a lookup on from running, or reads its state with to = LOOKUP_RUNNING.
   Returns the state it had. */
static int lookup_leave(LiveLookup *lookup, int to)
{
#ifdef _WIN32
    return (int)InterlockedCompareExchange(&lookup->state, to, LOOKUP_RUNNING);
#else
    int was = LOOKUP_RUNNING;
    atomic_compare_exchange_strong(&lookup->state, &was, to);
    return was;
#endif
}

#ifdef _WIN32
static DWORD WINAPI lookup_thread(void *context)
#else
static void *lookup_thread(void *context)
#endif
{
    LiveLookup *lookup = context;
    const bool found = lookup->resolve(lookup->host, &lookup->address);
    /* The transport closed meanwhile: nobody else will free it. */
    if (lookup_leave(lookup, found ? LOOKUP_FOUND : LOOKUP_FAILED) == LOOKUP_DROPPED) free(lookup);
    return 0;
}

static LiveLookup *lookup_start(const char *host)
{
    LiveLookup *lookup = calloc(1u, sizeof *lookup); /* zeroed: LOOKUP_RUNNING */
    if (lookup == NULL) return NULL;
    memcpy(lookup->host, host, strlen(host) + 1u);
    lookup->resolve = resolver;
#ifdef _WIN32
    const HANDLE thread = CreateThread(NULL, 0u, lookup_thread, lookup, 0u, NULL);
    if (thread != NULL) {
        CloseHandle(thread);
        return lookup;
    }
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, lookup_thread, lookup) == 0) {
        pthread_detach(thread);
        return lookup;
    }
#endif
    free(lookup);
    return NULL;
}

/* An IPv4 or IPv6 address needs no lookup. */
static bool literal_address(const char *host, RecompNetAddr *address)
{
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
    memset(&v4, 0, sizeof v4);
    memset(&v6, 0, sizeof v6);
    v4.sin_family = AF_INET;
    v6.sin6_family = AF_INET6;
    if (inet_pton(AF_INET, host, &v4.sin_addr) == 1)
        return netplay_addr_from_sockaddr((const struct sockaddr *)&v4, address);
    if (inet_pton(AF_INET6, host, &v6.sin6_addr) == 1) /* ::ffff:a.b.c.d is IPv4 */
        return netplay_addr_from_sockaddr((const struct sockaddr *)&v6, address);
    return false;
}

/* Looks the server up and opens the socket from the first request on, so a
   player who never logs on sends no lookup and meets no firewall prompt. The
   lookup never holds a request: it runs on its own thread, and the request
   that finds it done opens the socket and goes out, which is the client's
   resend 500 ms later. A failure is tried again 5 s after it began. */
static bool live_socket_up(void)
{
    if (live.open) return true;
    if (!live.started) return false;
    RecompNetAddr address;
    memset(&address, 0, sizeof address);
    if (live.lookup != NULL) {
        const int state = lookup_leave(live.lookup, LOOKUP_RUNNING);
        if (state == LOOKUP_RUNNING) return false;
        address = live.lookup->address;
        free(live.lookup);
        live.lookup = NULL;
        if (state != LOOKUP_FOUND) {
            fprintf(stderr, "recomp live: cannot resolve the matchmaker %s\n", live.server_host);
            return false;
        }
    } else {
        const uint64_t now = netplay_now_ms();
        if (now < live.retry_ms) return false;
        live.retry_ms = now + 5000u;
        if (!literal_address(live.server_host, &address)) {
            live.lookup = lookup_start(live.server_host);
            if (live.lookup == NULL) fprintf(stderr, "recomp live: cannot start the matchmaker lookup\n");
            return false;
        }
    }
    if (!recomp_netplay_listen(&live.net, 0u)) {
        fprintf(stderr, "recomp live: cannot open the socket\n");
        return false;
    }
    if (address.family == 6u && !live.net.socket_ipv6)
        fprintf(stderr, "recomp live: the matchmaker has only an IPv6 address and this host has no IPv6 socket\n");
    live.net.match.server = address;
    live.net.match.server.port = htons(live.server_port);
    live.open = true;
    return true;
}

void recomp_live_transport_close(void)
{
    recomp_live_transport_unbind_rollback();
    if (live.open) recomp_netplay_close(&live.net);
    /* A lookup still running is left to its thread, which frees it. */
    if (live.lookup != NULL && lookup_leave(live.lookup, LOOKUP_DROPPED) != LOOKUP_RUNNING) free(live.lookup);
    memset(&live, 0, sizeof live);
}

void recomp_live_transport_set_server_handler(RecompLiveServerHandler handler)
{
    live.handler = handler;
}

/* packet is a whole "D2MM" request: magic, version and kind, then place for
   the nonce and the cookie, then the body. The transport writes its socket's
   nonce and the server's cookie, and keeps the request to send again when a
   new cookie answers it. */
void recomp_live_transport_send_server(const uint8_t *packet, size_t size)
{
    if (packet == NULL || !live_socket_up()) return;
    if (size < MATCH_ASKED || size > LIVE_MATCH_BYTES || size > sizeof live.asked) return;
    if (memcmp(packet, MATCH_MAGIC, sizeof MATCH_MAGIC) != 0 || packet[4] != MATCH_VERSION) return;
    memcpy(live.asked, packet, size);
    memcpy(live.asked + MATCH_HEADER, live.net.match.nonce, RECOMP_NETPLAY_TOKEN_BYTES);
    memcpy(live.asked + MATCH_BODY, live.net.match.cookie, RECOMP_NETPLAY_TOKEN_BYTES);
    live.asked_size = size;
    live.asked_ms = netplay_now_ms();
    netplay_send_raw(&live.net, &live.net.match.server, live.asked, size);
}

bool recomp_live_transport_local_endpoint(uint32_t *address, uint16_t *port)
{
    *address = 0u;
    *port = 0u;
    if (!live.open || live.net.match.server.family != 4u) return false;
    struct sockaddr_storage bound;
    SocketLength bound_size = sizeof bound;
    if (getsockname((SOCKET)live.net.socket, (struct sockaddr *)&bound, &bound_size) != 0)
        return false;
    RecompNetAddr bound_addr;
    if (!netplay_addr_from_sockaddr((const struct sockaddr *)&bound, &bound_addr) || bound_addr.port == 0u)
        return false;
    uint32_t local = bound_addr.family == 4u ? recomp_net_addr_ipv4(&bound_addr) : 0u;
    if (local == htonl(INADDR_ANY)) {
        /* A connected UDP socket takes the source address of its route to the
           server; connect sends nothing. */
        const SOCKET route = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (route == INVALID_SOCKET) return false;
        struct sockaddr_in server, chosen;
        memset(&server, 0, sizeof server);
        server.sin_family = AF_INET;
        server.sin_addr.s_addr = recomp_net_addr_ipv4(&live.net.match.server);
        server.sin_port = live.net.match.server.port;
        SocketLength chosen_size = sizeof chosen;
        if (connect(route, (const struct sockaddr *)&server, sizeof server) == 0 &&
            getsockname(route, (struct sockaddr *)&chosen, &chosen_size) == 0 && chosen.sin_family == AF_INET)
            local = chosen.sin_addr.s_addr;
        closesocket(route);
    }
    /* A loopback address reaches no other machine. */
    if (local == htonl(INADDR_ANY) || (ntohl(local) >> 24) == 127u) return false;
    *address = local;
    *port = bound_addr.port;
    return true;
}

bool recomp_live_transport_wait_readable(unsigned milliseconds)
{
    if (!live.open) return false;
    /* A rollback packet already queued is readable now, whatever the socket holds. */
    if (live.rollback_count != 0u) return true;
    const SOCKET handle = (SOCKET)live.net.socket;
#ifdef _WIN32
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(handle, &readable);
    struct timeval timeout;
    timeout.tv_sec = (long)(milliseconds / 1000u);
    timeout.tv_usec = (long)(milliseconds % 1000u) * 1000L;
    return select((int)handle + 1, &readable, NULL, NULL, &timeout) > 0;
#else
    struct pollfd pfd;
    pfd.fd = (int)handle;
    pfd.events = POLLIN;
    pfd.revents = 0;
    const int timeout = milliseconds > (unsigned)INT_MAX ? INT_MAX : (int)milliseconds;
    return poll(&pfd, 1, timeout) > 0 && (pfd.revents & POLLIN) != 0;
#endif
}

/* Whether an introduction names the endpoints and pair token the peer holds. */
static bool intro_same_route(const LivePeer *peer, const RecompLivePeerIntro *intro)
{
    return recomp_net_addr_equal(&peer->address[0], &intro->public_endpoint) &&
        recomp_net_addr_equal(&peer->address[1], &intro->lan_endpoint) &&
        memcmp(peer->token, intro->token, sizeof peer->token) == 0;
}

void recomp_live_transport_peer(const RecompLivePeerIntro *intro)
{
    if (!live.open || live.local_ina == 0u || intro == NULL || intro->virtual_ina == 0u ||
        intro->virtual_ina == live.local_ina)
        return;
    LivePeer *peer = peer_claim(intro->virtual_ina, true);
    if (peer == NULL) return;
    const bool known = peer->state == PEER_INTRODUCED;
    const bool moved = known && !intro_same_route(peer, intro);
    /* The same introduction again says nothing new, and it must not restart a
       punch that is already under way. */
    /* A relay the peer fell back to stays until a direct path replaces it; a
       switch into or out of --relay-only is a change. */
    if (known && !moved && peer->relay_forced == intro->relay && (!intro->relay || peer->relay)) {
        if (peer->relay) {
            const uint64_t now = netplay_now_ms();
            if (now > peer->punch_start + LIVE_UPGRADE_WINDOW_MS) peer_arm_upgrade(peer, now, true);
        }
        return;
    }
    const uint64_t now = netplay_now_ms();
    peer->state = PEER_INTRODUCED;
    peer->address[0] = intro->public_endpoint;
    peer->address[1] = intro->lan_endpoint;
    memcpy(peer->token, intro->token, sizeof peer->token);
    peer->last_ms = now;
    if (moved) {
        /* Another pairing, or other endpoints: the old route is dead, so forget
           it and let punching or the relay start over. */
        peer->heard = false;
        peer->connected = false;
        peer->relay = false;
        memset(&peer->address_now, 0, sizeof peer->address_now);
        peer->last_direct_ms = 0u;
        peer->opus = false; /* perhaps another runner: it must say so again */
        peer->hello_ms = 0u;
        peer->voice_hello_reply_ms = 0u;
    }
    const bool was_forced = peer->relay_forced;
    peer->relay_forced = intro->relay;
    if (moved || !known) {
        peer->punch_start = now;
        peer->next_punch = 0u; /* the next pump sends the first punch */
        char ina[16];
        ina_text(intro->virtual_ina, ina);
        fprintf(stderr, "recomp live: the matchmaker %s %s\n", moved ? "moved" : "introduced", ina);
    } else if (was_forced && !intro->relay) {
        /* Leaving --relay-only reopens the direct-upgrade punch window. */
        peer_arm_upgrade(peer, now, true);
    }
    if (intro->relay) {
        /* Entering --relay-only closes any old direct path too. */
        peer->connected = false;
        memset(&peer->address_now, 0, sizeof peer->address_now);
        peer->last_direct_ms = 0u;
        peer_relay_on(peer, "the matchmaker paired us on the relay", now);
    }
    /* The datagrams that waited for a route go out once the peer answers the
       punch; an unchanged introduction keeps what the old path flushed. */
}

/* 0 forgets every peer, as a logoff does. */
void recomp_live_transport_forget(uint32_t virtual_ina)
{
    if (virtual_ina == 0u) {
        unsigned forgot = 0u;
        for (unsigned i = 0u; i < LIVE_PEERS; ++i)
            if (live.peers[i].state != PEER_FREE) {
                peer_clear(&live.peers[i]);
                ++forgot;
            }
        live.guest_head = 0u;
        live.guest_count = 0u;
        live.rollback_head = 0u;
        live.rollback_count = 0u;
        live.voice_head = 0u;
        live.voice_count = 0u;
        discard_socket();
        if (forgot != 0u) fprintf(stderr, "recomp live: forgot all %u players\n", forgot);
        return;
    }
    LivePeer *peer = peer_find(virtual_ina);
    if (peer != NULL) {
        char ina[16];
        ina_text(virtual_ina, ina);
        fprintf(stderr, "recomp live: forgot %s\n", ina);
        peer_clear(peer);
    }
}

bool recomp_live_transport_heard(uint32_t virtual_ina)
{
    const LivePeer *peer = peer_find(virtual_ina);
    return peer != NULL && peer->state == PEER_INTRODUCED && peer->heard;
}

bool recomp_live_transport_relay(uint32_t virtual_ina)
{
    const LivePeer *peer = peer_find(virtual_ina);
    return peer != NULL && peer->relay;
}

void recomp_live_transport_set_local(uint32_t virtual_ina)
{
    live.local_ina = virtual_ina;
}

void recomp_live_transport_set_voice_opus(bool enabled)
{
    live.voice_opus = enabled;
}

bool recomp_live_transport_peer_opus(uint32_t virtual_ina)
{
    const LivePeer *peer = peer_find(virtual_ina);
    return live.voice_opus && peer != NULL && peer->state == PEER_INTRODUCED && peer->opus;
}

bool recomp_live_transport_voice_send(uint32_t virtual_ina, const uint8_t *data, size_t size)
{
    if (!live.open || !live.voice_opus || recomp_live_rollback_hidden() || data == NULL ||
        size <= GUEST_VOICE_HEAD || size > LIVE_VOICE_BYTES)
        return false;
    LivePeer *peer = peer_find(virtual_ina);
    if (peer == NULL || peer->state != PEER_INTRODUCED || !(peer->relay || peer->connected)) return false;
    if (peer->relay && size > LIVE_RELAY_BYTES) return false;
    peer_send_kind(peer, live.guest_port, GUEST_VOICE, data, size);
    return true;
}

int recomp_live_transport_voice_receive(uint32_t *virtual_ina, uint8_t *data, size_t capacity)
{
    if (data == NULL) return -1;
    /* Voice older than this is already too late to play; the pump may have stalled. */
    const uint64_t now = netplay_now_ms();
    while (live.voice_count != 0u && now - live.voice[live.voice_head].received_ms > LIVE_VOICE_STALE_MS) {
        live.voice_head = (uint16_t)((live.voice_head + 1u) % LIVE_VOICE_QUEUE);
        --live.voice_count;
    }
    if (live.voice_count == 0u) return -1;
    const LiveVoicePacket *slot = &live.voice[live.voice_head];
    const size_t copied = slot->size < capacity ? slot->size : capacity;
    memcpy(data, slot->data, copied);
    if (virtual_ina != NULL) *virtual_ina = slot->virtual_ina;
    live.voice_head = (uint16_t)((live.voice_head + 1u) % LIVE_VOICE_QUEUE);
    --live.voice_count;
    return (int)copied;
}

int recomp_live_transport_guest_send(uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size)
{
    if (!live.open || virtual_ina == 0u) return -1;
    if (size > LIVE_GUEST_BYTES || (size != 0u && data == NULL)) return -1;
    /* The frame ran once and sent this already; its effects were rewound with
       the rest of guest RAM, so say it went out. */
    if (session_frame() != UINT32_MAX && replaying()) return (int)size;
    if (live.guest_send_interceptor != NULL && live.guest_send_interceptor(virtual_ina, data, size))
        return (int)size;
    /* The other runner hears this player through Opus; the game's copy would play twice. */
    if (peer_voice_replaced(peer_find(virtual_ina), data, size)) return (int)size;
    LivePeer *peer = peer_for_send(virtual_ina);
    if (peer == NULL) return -1;
    if (!peer->relay || size <= LIVE_RELAY_BYTES) ++peer->sent_types[log_type(data, size)];
    peer->sent_ms = netplay_now_ms();
    if (!peer->waiting) {
        peer->waiting = true;
        peer->waiting_ms = peer->sent_ms;
    }
    if (peer->relay && size > LIVE_RELAY_BYTES) return -2; /* the relay cannot carry it */
    if (!peer->relay && !peer->connected) {
        /* No path yet: the datagram waits until the peer answers a punch. */
        peer_queue(peer, port, data, size);
        return (int)size;
    }
    /* The batch before this one, which no pump has sent again, keeps its
       place ahead of the lockstep's next batch, stop or start. */
    if (size > 2u && data[2] == 9u) peer_send_again(peer);
    peer_send(peer, port, data, size);
    if (lockstep_batch(data, size)) {
        memcpy(peer->again, data, size);
        peer->again_port = port;
        peer->again_size = (uint16_t)size;
        peer->again_ms = peer->sent_ms + LIVE_LOCKSTEP_AGAIN_MS;
    }
    return (int)size;
}

/* A frame run again after a rewind receives the datagrams its first run did,
   in the same order. */
static int replay_frame(uint32_t frame, uint8_t *data, size_t capacity, uint32_t *virtual_ina, uint16_t *port)
{
    if (frame != live.replay_frame) {
        live.replay_frame = frame;
        live.replay_at = 0u;
    }
    if (live.log_head == 0u) return -1;
    /* Only the slots written this session hold entries, oldest first; once the
       log has wrapped that is all of them, starting at the next to be written. */
    const uint32_t count = live.log_head < LIVE_RECV_LOG ? live.log_head : LIVE_RECV_LOG;
    const uint32_t first = live.log_head < LIVE_RECV_LOG ? 0u : live.log_head % LIVE_RECV_LOG;
    uint32_t seen = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t slot = (first + i) % LIVE_RECV_LOG;
        const LiveLogEntry *entry = &live.log[slot];
        if (entry->frame != frame || entry->size == 0u) continue;
        if (seen++ < live.replay_at) continue;
        ++live.replay_at;
        const size_t copied = entry->size < capacity ? entry->size : capacity;
        if (copied != 0u) memcpy(data, live.log_data[slot], copied);
        if (virtual_ina != NULL) *virtual_ina = entry->virtual_ina;
        if (port != NULL) *port = entry->port;
        return (int)copied;
    }
    return -1;
}

int recomp_live_transport_guest_receive(uint8_t *data, size_t capacity, uint32_t *virtual_ina, uint16_t *port)
{
    if (!live.open) return -1;
    const uint32_t frame = session_frame();
    if (frame != UINT32_MAX && replaying()) return replay_frame(frame, data, capacity, virtual_ina, port);
    /* The pump runs here too, so a recvfrom-only frame still hears the socket;
       a queued datagram needs no read, and the queue's next empty call makes one. */
    if (live.guest_count == 0u) recomp_live_transport_pump(netplay_now_ms());
    if (live.guest_count == 0u) return -1;
    const LiveGuestPacket *slot = &live.guest[live.guest_head];
    const size_t size = slot->size;
    const size_t copied = size < capacity ? size : capacity;
    if (copied != 0u) memcpy(data, slot->data, copied);
    if (virtual_ina != NULL) *virtual_ina = slot->virtual_ina;
    if (port != NULL) *port = slot->port;
    if (frame != UINT32_MAX && !(size >= 3u && slot->data[2] == 7u)) {
        /* Voice datagrams (type 7) stay off the rollback replay log: they do not
           affect gameplay state and must not replay or evict gameplay packets. */
        const uint32_t at = live.log_head++ % LIVE_RECV_LOG;
        LiveLogEntry *entry = &live.log[at];
        entry->frame = frame;
        entry->virtual_ina = slot->virtual_ina;
        entry->port = slot->port;
        entry->size = slot->size;
        if (size != 0u) memcpy(live.log_data[at], slot->data, size);
    }
    live.guest_head = (uint16_t)((live.guest_head + 1u) % LIVE_GUEST_QUEUE);
    --live.guest_count;
    return (int)copied;
}

/* The bound session's sends go to the opponent as guest datagrams, and its
   receives come from the queue peer_packet filled. */
static void rollback_send(const RecompNetplay *net, const uint8_t *packet, size_t size)
{
    (void)net;
    if (!live.rollback_bound || size > RECOMP_NETPLAY_MAX_PACKET) return;
    LivePeer *peer = peer_for_send(live.rollback_ina);
    if (peer == NULL) return;
    if (!peer->relay && !peer->connected) {
        peer_queue(peer, live.guest_port, packet, size);
        return;
    }
    peer_send(peer, live.guest_port, packet, size);
}

static int rollback_receive(RecompNetplay *net, uint8_t *packet, size_t capacity, RecompNetAddr *from)
{
    (void)net;
    /* The session's wait loops do not return to the runner's frame, so its
       receives read the socket too, as the guest's recvfrom does. */
    if (live.rollback_count == 0u) recomp_live_transport_pump(netplay_now_ms());
    if (!live.rollback_bound || live.rollback_count == 0u) return -1;
    const LiveRollbackPacket *slot = &live.rollback[live.rollback_head];
    const size_t size = slot->size < capacity ? slot->size : capacity;
    memcpy(packet, slot->data, size);
    /* netplay_from_peer compares the source to the bound opponent, so the
       source is that, whatever port the sender's own socket had. */
    *from = recomp_net_addr_from_ipv4(live.rollback_ina, htons(LIVE_GUEST_PORT));
    live.rollback_head = (uint16_t)((live.rollback_head + 1u) % LIVE_ROLLBACK_QUEUE);
    --live.rollback_count;
    return (int)size;
}

static const RecompNetplayRoute ROLLBACK_ROUTE = {rollback_send, rollback_receive};

bool recomp_live_transport_bind_rollback(uint32_t opponent_ina, RecompNetplay *net)
{
    recomp_live_transport_unbind_rollback();
    if (net == NULL || opponent_ina == 0u) return false;
    if (!netplay_set_route(net, &ROLLBACK_ROUTE)) return false;
    /* What netplay_from_peer and the session's logs compare against, so its
       existing checks hold unchanged on the new path. */
    net->peer = recomp_net_addr_from_ipv4(opponent_ina, htons(LIVE_GUEST_PORT));
    live.rollback_bound = true;
    live.rollback_ina = opponent_ina;
    live.rollback_net = net;
    live.rollback_head = 0u;
    live.rollback_count = 0u;
    /* Starting a fight against a relayed (non-forced) opponent reopens fast
       direct-upgrade punching so a previous session's fallback does not linger. */
    LivePeer *peer = peer_find(opponent_ina);
    if (peer != NULL && peer->relay) peer_arm_upgrade(peer, netplay_now_ms(), true);
    return true;
}

void recomp_live_transport_unbind_rollback(void)
{
    if (!live.rollback_bound) return;
    (void)netplay_set_route(live.rollback_net, NULL);
    live.rollback_bound = false;
    live.rollback_ina = 0u;
    live.rollback_net = NULL;
    live.rollback_head = 0u;
    live.rollback_count = 0u;
}

/* A new session counts frames from 0 again, so the last session's datagrams
   must not replay in it (stale entries broke rematches), and neither may the
   last session's rollback packets. The guest's own queue stays: after a KO the
   game's lockstep takes over and needs the datagrams the other side already
   sent. The per-peer queues hold datagrams still waiting for a route; only
   their rollback packets are dropped, as they would reach the new session. */
static void clear_log(void)
{
    live.log_head = 0u; /* the entries are read only below it */
    live.replay_frame = UINT32_MAX;
    live.replay_at = 0u;
}

static void clear_rollback(void)
{
    live.rollback_head = 0u;
    live.rollback_count = 0u;
    for (unsigned i = 0u; i < LIVE_PEERS; ++i) {
        LivePeer *peer = &live.peers[i];
        if (peer->state == PEER_FREE) continue;
        for (uint16_t n = peer->queue_count; n != 0u; --n) {
            const LiveQueued front = peer->queue[peer->queue_head];
            peer->queue_head = (uint16_t)((peer->queue_head + 1u) % LIVE_PEER_QUEUE);
            --peer->queue_count;
            if (rollback_packet(front.data, front.size)) continue;
            peer->queue[(peer->queue_head + peer->queue_count) % LIVE_PEER_QUEUE] = front;
            ++peer->queue_count;
        }
    }
}

void recomp_live_transport_frame_begin(void)
{
    /* Shown frames never replay, so without this a second rewind to the frame
       last replayed would resume past what the first run handed out. */
    live.replay_frame = UINT32_MAX;
}

void recomp_live_transport_session_begin(void)
{
    /* The last match's pads, acks and goodbye may still be in the socket; read
       them now so the clear drops them instead of the new session's first pump
       queueing them. */
    if (live.open) receive_all();
    clear_log();
    clear_rollback();
}

void recomp_live_transport_session_end(void)
{
    clear_log();
    clear_rollback();
}

void recomp_live_transport_set_guest_send_interceptor(RecompLiveGuestSendInterceptor interceptor)
{
    live.guest_send_interceptor = interceptor;
}

void recomp_live_transport_inject_guest(uint32_t virtual_ina, const uint8_t *data, size_t size)
{
    if (virtual_ina == 0u || data == NULL || size == 0u || size > LIVE_GUEST_BYTES) return;
    queue_guest(virtual_ina, live.guest_port, data, size);
}

/* Type 6 (online_receive_datagrams 0x2a50a1 -> session_remove_player_by_xuid 0x29ce40): removes the
   departing player's XUID from g_session_players, which drops the session count,
   broadcasts the roster, sets g_online_lockstep_flags bit 0 so
   online_emergency_rival_lost ends the fight cleanly, and migrates the host on a
   client whose host left. Type 17 is not a leave: the game sends it only to
   refuse a join (0x2a4e9a), and its handler (0x2a4ff7) strands a session that
   is already playing. */
static void pack_player_left(uint8_t leave[11], uint64_t xuid)
{
    leave[0] = 9u;
    leave[1] = 0u;
    leave[2] = 6u;
    memcpy(leave + 3u, &xuid, sizeof xuid);
}

void recomp_live_transport_session_player_left(uint32_t virtual_ina, uint64_t xuid)
{
    if (virtual_ina == 0u || xuid == 0u) return;
    uint8_t leave[11];
    pack_player_left(leave, xuid);
    queue_guest(virtual_ina, live.guest_port, leave, sizeof leave);
}

void recomp_live_transport_notify_host_player_left(uint32_t target_ina, uint64_t xuid)
{
    if (target_ina == 0u || xuid == 0u) return;
    uint8_t leave[11];
    pack_player_left(leave, xuid);
    (void)recomp_live_transport_guest_send(target_ina, live.guest_port, leave, sizeof leave);
}

/* --- the guest's winsock and XNet transport thunks --- */

/* socket(af, type, protocol): the game's one UDP socket, carried on the
   transport's, which opens with the first matchmaker request. */
static void live_socket(void)
{
    kernel_return(3u, 0x100u);
}

/* bind(s, name, namelen): keeps the guest's port for its XNADDR and packets.
   The host socket's port is the one the matchmaker sees. */
static void live_bind(void)
{
    const uint32_t name = kernel_arg(2u);
    if (name != 0u) memcpy(&live.guest_port, recomp_memory(name + 2u, 2u), 2u);
    kernel_return(3u, 0u);
}

/* ioctlsocket(s, cmd, argp): the socket is already non-blocking. */
static void live_ioctlsocket(void)
{
    kernel_return(3u, 0u);
}

static void live_closesocket(void)
{
    kernel_return(1u, 0u);
}

static void live_shutdown(void)
{
    kernel_return(2u, 0u);
}

static void live_wsa_last_error(void)
{
    kernel_return(0u, live.last_error);
}

/* sendto(s, buf, len, flags, to, tolen): the guest's sockaddr_in names the
   other player's virtual address on the game's port. */
static void live_sendto(void)
{
    const uint32_t buffer = kernel_arg(2u), size = kernel_arg(3u), to = kernel_arg(5u);
    if (to == 0u || size > LIVE_GUEST_BYTES) {
        live.last_error = LIVE_WSAEMSGSIZE;
        kernel_return(6u, 0xffffffffu);
        return;
    }
    const uint8_t *name = recomp_memory(to, 8u);
    uint32_t virtual_ina;
    uint16_t port;
    memcpy(&port, name + 2u, 2u);
    memcpy(&virtual_ina, name + 4u, 4u);
    const int sent = recomp_live_transport_guest_send(virtual_ina, port,
        size != 0u ? recomp_memory(buffer, size) : NULL, size);
    if (sent < 0) {
        live.last_error = sent == -2 ? LIVE_WSAEMSGSIZE : LIVE_WSAEHOSTUNREACH;
        kernel_return(6u, 0xffffffffu);
        return;
    }
    kernel_return(6u, (uint32_t)sent);
}

/* recvfrom(s, buf, len, flags, from, fromlen): never blocks; WSAEWOULDBLOCK
   when nothing is queued. The guest's source is the virtual address and port
   the datagram's header carried. */
static void live_recvfrom(void)
{
    const uint32_t buffer = kernel_arg(2u), length = kernel_arg(3u);
    const uint32_t from = kernel_arg(5u), from_length = kernel_arg(6u);
    uint8_t data[LIVE_GUEST_BYTES];
    uint32_t virtual_ina = 0u;
    uint16_t port = 0u;
    int size;
    /* A frame run again after a rewind receives the same datagrams, so it
       drops the same ones. */
    while ((size = recomp_live_transport_guest_receive(data, sizeof data, &virtual_ina, &port)) >= 0 &&
        !recomp_live_game_datagram_ok(data, (size_t)size)) {
        /* The game's own empty replies come every second; keep the line for real rejections. */
        if (recomp_live_game_datagram_expected_drop(data, (size_t)size)) continue;
        static uint32_t said; /* one line per type */
        const unsigned type = size >= 3 ? data[2] : 0u;
        if (type < 32u && (said & 1u << type) == 0u) {
            said |= 1u << type;
            fprintf(stderr, "recomp live: dropped a malformed type-%u game datagram (%d bytes)\n", type, size);
        }
    }
    if (size < 0) {
        live.last_error = LIVE_WSAEWOULDBLOCK;
        kernel_return(6u, 0xffffffffu);
        return;
    }
    const size_t copied = (size_t)size < length ? (size_t)size : length;
    if (copied != 0u) memcpy(recomp_memory(buffer, copied), data, copied);
    if (from != 0u) {
        uint8_t *guest = recomp_memory(from, 16u);
        memset(guest, 0, 16u);
        guest[0] = 2u; /* AF_INET */
        memcpy(guest + 2u, &port, 2u);
        memcpy(guest + 4u, &virtual_ina, 4u);
    }
    if (from_length != 0u) *recomp_memory_u32(from_length) = 16u;
    kernel_return(6u, (uint32_t)copied);
}

/* XNetXnAddrToInAddr(xnaddr, kid, inaddr): the virtual address stands in for
   both ina and inaOnline, as the matchmaker gave it at logon. */
static void live_xnaddr_to_inaddr(void)
{
    const uint32_t xnaddr = kernel_arg(1u), inaddr = kernel_arg(3u);
    (void)kernel_arg(2u);
    if (xnaddr != 0u && inaddr != 0u) memcpy(recomp_memory(inaddr, 4u), recomp_memory(xnaddr, 4u), 4u);
    kernel_return(3u, 0u);
}

/* XNetInAddrToXnAddr(ina, xnaddr, kid): an XNADDR for a virtual address, whose
   MAC comes from the address since the XUID is not known here. */
static void live_inaddr_to_xnaddr(void)
{
    const uint32_t inaddr = kernel_arg(1u), xnaddr = kernel_arg(2u), kid = kernel_arg(3u);
    if (xnaddr != 0u) {
        uint8_t *out = recomp_memory(xnaddr, 0x24u);
        uint8_t ina[4];
        memcpy(ina, &inaddr, 4u);
        memset(out, 0, 0x24u);
        memcpy(out, ina, 4u);
        memcpy(out + 4u, ina, 4u);
        out[10] = 0x00u; /* 00:50:F2, the Xbox NIC's prefix */
        out[11] = 0x50u;
        out[12] = 0xf2u;
        out[13] = ina[1];
        out[14] = ina[2];
        out[15] = ina[3];
    }
    if (kid != 0u) memset(recomp_memory(kid, 8u), 0, 8u);
    kernel_return(3u, 0u);
}

RecompFunction recomp_live_transport_lookup(uint32_t guest_address)
{
    switch (guest_address) {
    case 0x00381019u: return live_socket;
    case 0x00381054u: return live_bind;
    case 0x0038103au: return live_ioctlsocket;
    case 0x00381024u: return live_closesocket;
    case 0x0038102fu: return live_shutdown;
    case 0x003810a2u: return live_recvfrom;
    case 0x003810c0u: return live_sendto;
    case 0x003814d3u: return live_wsa_last_error;
    case 0x00380f9fu: return live_xnaddr_to_inaddr;
    case 0x00381109u: return live_inaddr_to_xnaddr;
    default: return NULL;
    }
}
