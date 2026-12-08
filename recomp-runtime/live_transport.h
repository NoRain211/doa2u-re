/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TRANSPORT_H
#define DOA2U_RECOMP_LIVE_TRANSPORT_H

/* One UDP socket for everything Live: the matchmaker's packets, each peer's
   game datagrams (the guest's socket on port 1000), and the rollback session
   with the current opponent. The matchmaker must see the same socket the peers
   punch to, so nothing else opens one. live_transport.c owns it and demuxes by
   magic: "D2MM" to the server handler, "D2GD" to the guest queues, the
   rollback magics ("D2R2", "D2BY", ...) to the rollback queue. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "netplay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What the matchmaker's LPEER or LPEER6 told both players of a pairing. */
typedef struct RecompLivePeerIntro {
    uint32_t virtual_ina;      /* network order; always IPv4, as the guest's XNADDR holds it */
    RecompNetAddr public_endpoint; /* port 0 when unknown */
    RecompNetAddr lan_endpoint;
    bool relay;                /* --relay-only or punching failed: through the server */
    uint8_t token[8];          /* the pair's token, which both sides' punches carry */
} RecompLivePeerIntro;

/* Keeps the server; the first request (recomp_live_transport_send_server)
   starts the server's name lookup on a thread of its own, and the socket opens
   once the name is found, so a request goes out from the first one sent after
   that. No request waits for the lookup. False for a bad server. */
bool recomp_live_transport_open(const char *server_host, uint16_t server_port);
/* How a name is looked up: recomp_netplay_resolve_addr unless the test makes
   it slow. NULL restores it. */
typedef bool (*RecompLiveResolver)(const char *host, RecompNetAddr *address);
void recomp_live_transport_set_resolver(RecompLiveResolver resolver);
void recomp_live_transport_close(void);
/* Reads every queued packet and demuxes it; resends punches. Called once per
   frame and from the guest's recvfrom. */
void recomp_live_transport_pump(uint64_t now_ms);

/* Matchmaker. */
typedef void (*RecompLiveServerHandler)(const uint8_t *packet, size_t size);
void recomp_live_transport_set_server_handler(RecompLiveServerHandler handler);
void recomp_live_transport_send_server(const uint8_t *packet, size_t size);
/* The socket's LAN address and bound port (network order), as the route to
   the matchmaker leaves this machine; false and zeros while the socket is
   closed or the address is loopback. Nothing is sent to find it. */
bool recomp_live_transport_local_endpoint(uint32_t *address, uint16_t *port);
/* The socket's nonce, as the matchmaker's other packets carry it. */
void recomp_live_transport_nonce(uint8_t nonce[8]);
/* Waits up to milliseconds for a datagram to be ready on the host socket,
   without reading it; false when none came or the socket is closed. The
   tests use it before the pump, which reads without waiting. */
bool recomp_live_transport_wait_readable(unsigned milliseconds);

/* Peers, from the matchmaker's LPEER or LPEER6. */
void recomp_live_transport_peer(const RecompLivePeerIntro *intro);
/* Drops one player's slot and route, or every one of them for address 0 (a
   logoff). The table also evicts its stalest peer when a new one needs a slot. */
void recomp_live_transport_forget(uint32_t virtual_ina);
bool recomp_live_transport_reachable(uint32_t virtual_ina);
/* True while this peer's datagrams go through the matchmaker's relay, so a
   caller can slow its repeats to the relay's packet budget. */
bool recomp_live_transport_relay(uint32_t virtual_ina);
/* Whether a packet from that player passed the token or path check since its
   introduction, which tells the client its CONNECT has done its work. */
bool recomp_live_transport_heard(uint32_t virtual_ina);
/* The local player's virtual address once logged on. */
void recomp_live_transport_set_local(uint32_t virtual_ina);

/* The guest's datagrams. Send returns the bytes taken (queued while the peer
   connects); receive returns the size, or -1 when none is queued. */
int recomp_live_transport_guest_send(uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size);
int recomp_live_transport_guest_receive(uint8_t *data, size_t capacity, uint32_t *virtual_ina, uint16_t *port);

/* Host Opus voice (live_voice.c), as "D2GD" kind 4 datagrams that never reach
   the game: [u8 version 1][u16 BE sequence][Opus frame]. While enabled, the
   transport sends each peer with a path a bodiless HELLO ([1][0][0]) every
   2 s until a kind-4 datagram comes back; from then on that peer is an Opus
   peer, and the game's own voice (type 7) to and from it is dropped, so a
   runner without Opus voice keeps the game's voice. Send drops a frame on a
   hidden rollback frame, to a peer without a path, or one too big for the
   relay; neither call counts as game traffic or keeps a peer alive. Receive
   returns the size, or -1 when none is queued. */
void recomp_live_transport_set_voice_opus(bool enabled);
bool recomp_live_transport_peer_opus(uint32_t virtual_ina);
bool recomp_live_transport_voice_send(uint32_t virtual_ina, const uint8_t *data, size_t size);
int recomp_live_transport_voice_receive(uint32_t *virtual_ina, uint8_t *data, size_t capacity);

/* QoS: the game's XNetQosLookup on the same socket. live_xapi.c starts one
   request per guest handle (slot 0..RECOMP_LIVE_QOS_SLOTS-1); the transport
   probes each address's peer on the route its game datagrams use, so a
   direct pairing measures the direct path and a relayed one the relay. A
   peer's runner that predates the probes ignores them, and the entry falls
   back to the shipped 50 ms. An address never paired (a search result) is
   probed through the matchmaker (MATCH_SEARCH_QOS) and falls back the same
   way. A peer forgotten mid-request is the console's no-reply entry
   (complete, wRtt 0xffff). */
enum { RECOMP_LIVE_QOS_SLOTS = 8, RECOMP_LIVE_QOS_PROBES = 5 };
typedef enum RecompLiveQosState {
    RECOMP_LIVE_QOS_PENDING = 0,
    RECOMP_LIVE_QOS_ANSWERED = 1, /* the peer's runner answered the probes */
    RECOMP_LIVE_QOS_NO_REPLY = 2, /* the peer was forgotten mid-request */
    RECOMP_LIVE_QOS_FALLBACK = 3, /* no answer, or never paired: the 50 ms default */
} RecompLiveQosState;
typedef struct RecompLiveQosEntry {
    uint16_t rtt_min_ms;      /* 0 until the entry settles */
    uint16_t rtt_med_ms;
    uint16_t probes_sent;
    uint16_t probes_received;
    uint8_t state;            /* RecompLiveQosState */
} RecompLiveQosEntry;
/* Starts (or restarts) one request; false when the slot or count is bad. */
bool recomp_live_transport_qos_start(unsigned slot, const uint32_t *virtual_inas, uint32_t count);
/* Copies what is known so far; returns the entries written and reports
   whether every entry has settled. */
uint32_t recomp_live_transport_qos_results(unsigned slot, RecompLiveQosEntry *out, uint32_t capacity,
    bool *done);
void recomp_live_transport_qos_stop(unsigned slot);
/* Whether a datagram is shaped as the game's own senders build it; the
   guest's recvfrom drops any other, since the game's handlers trust them. */
bool recomp_live_game_datagram_ok(const uint8_t *datagram, size_t size);
/* Whether a dropped datagram is one of the game's own empty type-15 replies
   (not chosen yet, handlers 0-3; not ready, handler 5), which it resends
   every second; recvfrom drops these without a log line. */
bool recomp_live_game_datagram_expected_drop(const uint8_t *datagram, size_t size);
/* The Live log's datagram counts by game type (the type byte at 2): "9x600
   ?x3" for the non-zero entries, the last index as "?" for any type past the
   others, or "none". Returns the length written, as snprintf does within
   capacity. Every 10 s the pump logs these per peer, and once when a peer it
   used to hear has gone quiet. */
size_t recomp_live_format_type_counts(char *out, size_t capacity, const uint32_t *counts, unsigned count);

/* The rollback session's channel to the opponent: fills net so netplay.c's
   send goes to the opponent's route and its receive reads the rollback queue. */
bool recomp_live_transport_bind_rollback(uint32_t opponent_ina, RecompNetplay *net);
void recomp_live_transport_unbind_rollback(void);

/* Session frames (see live_session.h): drop sends in hidden frames, log what
   each frame received the first time and give the same in a frame run again,
   drop the game's own lockstep packets (type 9) while a session runs. */
void recomp_live_transport_session_begin(void);
void recomp_live_transport_session_end(void);
/* Each run of a session frame starts here, so a frame run again replays all
   it first received, however many rewinds have reached it. */
void recomp_live_transport_frame_begin(void);
/* The other player left or went quiet and this console owns the session (host
   or migrating slot-0 successor): queue the game's type-6 player-left datagram
   locally with their XUID so this side removes them from g_session_players,
   broadcasts the updated type-10 roster, and ends the match. */
void recomp_live_transport_session_player_left(uint32_t virtual_ina, uint64_t xuid);
/* Send the same type-6 player-left datagram over the network to target_ina
   (the live host, or the slot-0 successor when the host dropped), so that
   console removes xuid and broadcasts type 10 without this client hijacking
   hostship. */
void recomp_live_transport_notify_host_player_left(uint32_t target_ina, uint64_t xuid);

/* DOA TV shadow-host hooks: inject a synthetic game datagram into the guest's
   recvfrom queue, and optionally intercept outgoing guest datagrams while
   slotless spectating so nothing is sent to the real lobby host or fighters. */
typedef bool (*RecompLiveGuestSendInterceptor)(uint32_t virtual_ina, const uint8_t *data, size_t size);
void recomp_live_transport_set_guest_send_interceptor(RecompLiveGuestSendInterceptor interceptor);
void recomp_live_transport_inject_guest(uint32_t virtual_ina, const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
