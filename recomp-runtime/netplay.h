#ifndef DOA2U_RECOMP_NETPLAY_H
#define DOA2U_RECOMP_NETPLAY_H

#include "rollback.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* UDP transport for a rollback session. Each packet carries every local pad
   the peer has not acknowledged, so a lost packet is covered by the next one
   and there is no resend. */
enum {
    RECOMP_NETPLAY_PAD_BYTES = 18u,
    RECOMP_NETPLAY_HEADER_BYTES = 34u,
    /* A run of identical pads: its length, then the pad. */
    RECOMP_NETPLAY_RUN_BYTES = 1u + RECOMP_NETPLAY_PAD_BYTES,
    RECOMP_NETPLAY_MAX_PADS = RECOMP_ROLLBACK_HISTORY,
    /* Under the 1,200 bytes the matchmaker relays (tools/matchmaker.py). Pads
       that are all different fit 60 runs; identical ones, all 64. */
    RECOMP_NETPLAY_MAX_PACKET = 1185u,
    RECOMP_NETPLAY_SYNC_FRAMES = 32u,
    /* Frame sync spreads each frame it waits over this many frames. */
    RECOMP_NETPLAY_SLEW_FRAMES = 4u,
    /* Sub-frame sync: shorter rolling window and finer per-frame micro-slew. */
    RECOMP_NETPLAY_MICRO_SYNC_FRAMES = 16u,
    RECOMP_NETPLAY_MICRO_SLEW_DIV = 16u,
    /* Desync checks a side keeps to compare with the other's newest. */
    RECOMP_NETPLAY_CHECKS = 8u,
    /* Per-span hashes of a desync check frame, sent once a side finds a desync. */
    RECOMP_NETPLAY_SPANS = 4u,
    RECOMP_NETPLAY_SPANS_BYTES = 8u + 8u * RECOMP_NETPLAY_SPANS,
    RECOMP_NETPLAY_TOKEN_BYTES = 8u, /* a socket's nonce and the matchmaker's cookie */
};

/* An IPv4 or IPv6 address and its port. family is 4 with the address in
   bytes[0..3], 6 with all 16, or 0 for none; the address bytes and the port
   are in network order. An IPv4 peer on the dual-stack socket is family 4,
   never ::ffff:a.b.c.d. */
typedef struct RecompNetAddr {
    uint8_t family;
    uint8_t bytes[16];
    uint16_t port;
} RecompNetAddr;

/* An IPv4 address and port, both in network order. */
static inline RecompNetAddr recomp_net_addr_from_ipv4(uint32_t address, uint16_t port)
{
    RecompNetAddr out;
    memset(&out, 0, sizeof out);
    out.family = 4u;
    memcpy(out.bytes, &address, 4u);
    out.port = port;
    return out;
}

/* The IPv4 address in network order; a Live peer's is its virtual address. */
static inline uint32_t recomp_net_addr_ipv4(const RecompNetAddr *address)
{
    uint32_t out;
    memcpy(&out, address->bytes, 4u);
    return out;
}

static inline bool recomp_net_addr_equal(const RecompNetAddr *a, const RecompNetAddr *b)
{
    return a->family == b->family && a->port == b->port &&
        memcmp(a->bytes, b->bytes, a->family == 6u ? 16u : 4u) == 0;
}

/* A socket's matchmaker (tools/matchmaker.py): its address and the tokens
   that prove each side. Live's transport (live_transport.c) owns the rest of
   the match: peers, their endpoints and the relay. */
typedef struct RecompNetplayMatch {
    RecompNetAddr server; /* port 0 means none */
    /* Random for each socket; the server's packets echo it, so forged ones are dropped. */
    uint8_t nonce[RECOMP_NETPLAY_TOKEN_BYTES];
    /* The server's proof of this socket's address, zeros until it sends one. */
    uint8_t cookie[RECOMP_NETPLAY_TOKEN_BYTES];
} RecompNetplayMatch;

typedef struct RecompNetplay {
    uintptr_t socket;
    bool socket_ipv6; /* AF_INET6 with IPV6_V6ONLY off, so it reaches IPv4 peers too */
    RecompNetAddr peer;
    bool peer_seen;
    uint32_t peer_ack;     /* local pads the peer holds */
    uint32_t peer_frame;   /* the peer's next frame when it last sent */
    /* One advantage per frame on each side. Sampling the peer once per local
       frame would count its stalls, when it sends nothing new, too often. */
    int32_t local_samples[RECOMP_NETPLAY_SYNC_FRAMES];
    int32_t peer_samples[RECOMP_NETPLAY_SYNC_FRAMES];
    uint32_t local_count;
    uint32_t peer_count;
    uint32_t cooldown;
    /* Round trip: from a local pad's first send until the peer says it holds it. */
    uint64_t pad_sent_ms[RECOMP_NETPLAY_MAX_PADS];
    uint32_t pads_stamped;
    /* When the peer's first packet came; a pad first sent before then would
       time the peer's start-up, not the round trip. */
    uint64_t contact_ms;
    uint32_t rtt_ms; /* smoothed over the last few samples */
    uint32_t rtt_jitter_ms; /* smoothed mean deviation of pad round trip */
    bool rtt_known;
    bool peer_left; /* the other runner said goodbye */
    bool peer_ended; /* the other runner's session failed, but it stays in the match */
    uint8_t peer_end_reason; /* the reason byte its goodbye carried; 0 when none came */
    /* Desync checks: hashes of guest RAM at frames both sides' pads are
       known for. Each packet carries this side's newest; frame 0 is none. */
    uint32_t check_frames[RECOMP_NETPLAY_CHECKS];
    uint64_t check_hashes[RECOMP_NETPLAY_CHECKS];
    uint32_t check_count;
    uint32_t peer_check_frame;
    uint64_t peer_check_hash;
    /* The other side's per-span hashes of the frame its desync check failed on; frame 0 is none. */
    uint32_t peer_span_frame;
    uint64_t peer_spans[RECOMP_NETPLAY_SPANS];
    RecompNetplayMatch match;
} RecompNetplay;

/* Binds port on all interfaces with no peer yet: one dual-stack IPv6 socket,
   or IPv4 alone where the host has no such socket. Live's transport sets the
   peer from the matchmaker's introductions. */
bool recomp_netplay_listen(RecompNetplay *net, uint16_t port);
/* A host name's address, with port 0: its IPv4 address when it has one, which
   either socket reaches, else its IPv6 one (an IPv6-only or NAT64 host). False
   when it does not resolve. It blocks for as long as the resolver takes, so
   the Live transport calls it on a thread of its own. */
bool recomp_netplay_resolve_addr(const char *host, RecompNetAddr *address);
void recomp_netplay_close(RecompNetplay *net);
/* Starts a session's counters over (peer state, round trip, sync samples and
   desync checks) and keeps the socket, the peer's address and the matchmaker's
   address and tokens. */
void recomp_netplay_reset_session(RecompNetplay *net);
/* True for a profile name that is not allowed online, or one too long to
   check. Takes UTF-8. */
bool recomp_netplay_name_banned(const char *name);
/* Word-aware check for multi-word chat messages: blocks the same slurs and
   codes (including spaced-out evasions) without flagging normal phrases whose
   adjacent words happen to join into a banned substring. */
bool recomp_netplay_chat_banned(const char *message);
void recomp_netplay_send(RecompNetplay *net, const RecompRollbackSession *session,
    int32_t advantage);
/* Tells the peer this runner is quitting or timed out on it (leaving), or
   that only its session failed, a few times since UDP may drop one. A failed
   session's nonzero reason byte rides a 5-byte copy ahead of the 4-byte one,
   which older runners still read. */
void recomp_netplay_send_goodbye(const RecompNetplay *net, bool leaving, uint8_t reason);
/* Sends this side's per-span hashes of a desync check frame, a few times since UDP may
   drop one, so the other side's log names the spans that differ. */
void recomp_netplay_send_spans(const RecompNetplay *net, uint32_t frame,
    const uint64_t spans[RECOMP_NETPLAY_SPANS]);
/* Drains the socket into the session. */
void recomp_netplay_receive(RecompNetplay *net, RecompRollbackSession *session);
/* Frames to wait now so neither side runs ahead: half the difference of the
   two averaged advantages, which cancels the latency both of them include.
   Call once per new frame with the advantage that frame sent. */
uint32_t recomp_netplay_wait_frames(RecompNetplay *net, int32_t advantage);
/* One frame of that wait, in `interval` ticks: banks a waiting frame's worth
   and returns what this frame may add to the grid, a quarter frame at most
   and never zero, so every wait drains. *slew keeps what is left. interval
   must not be zero. */
uint64_t recomp_netplay_slew_step(uint64_t *slew, uint32_t wait, uint64_t interval);
/* Sub-frame lead to wait in `interval` ticks using the latest MICRO_SYNC_FRAMES
   advantages: triggers past a quarter frame and spreads over 1/16-frame steps. */
uint64_t recomp_netplay_sync_slew(RecompNetplay *net, int32_t advantage, uint64_t interval);
/* One frame of micro-slew in `interval` ticks: banks add_ticks and drains at most
   1/MICRO_SLEW_DIV of a frame per call (at least 1 tick while non-zero). */
uint64_t recomp_netplay_micro_slew_step(uint64_t *slew, uint64_t add_ticks, uint64_t interval);
/* The input delay for a round trip: enough that the other side predicts at
   most the frames a rerun can hide within a 60 Hz frame. */
uint32_t recomp_netplay_input_delay(uint32_t rtt_ms);
/* Input delay for a measured round trip, jitter and hidden-frame budget. */
uint32_t recomp_netplay_input_delay_for(uint32_t rtt_ms, uint32_t jitter_ms, uint32_t hidden_frames);
/* The input delay lockstep frames need so the other side's pad arrives
   before its frame is due, at most the window. */
uint32_t recomp_netplay_lockstep_delay(uint32_t rtt_ms);
/* RECOMP_ROLLBACK_DELAY: frames to fix the input delay at, capped at the
   window. False for anything but a plain decimal number, so a negative or
   malformed value keeps the adaptive delay instead. */
bool recomp_netplay_parse_delay(const char *text, uint32_t *delay);
/* Keeps this side's hash of a confirmed frame for its packets to carry. */
void recomp_netplay_add_check(RecompNetplay *net, uint32_t frame, uint64_t hash);
/* This side's hash for the frame of the other side's newest check (peer_check_frame);
   false when this side has not hashed that frame or no longer keeps it. */
bool recomp_netplay_own_check(const RecompNetplay *net, uint64_t *mine);

size_t recomp_netplay_encode(const RecompNetplay *net, const RecompRollbackSession *session,
    int32_t advantage, uint8_t *packet);
/* RECOMP_NETPLAY_SPANS_BYTES: magic, frame, then each span's hash. */
size_t recomp_netplay_encode_spans(uint32_t frame, const uint64_t spans[RECOMP_NETPLAY_SPANS],
    uint8_t *packet);
/* False for a malformed packet, which changes nothing. A goodbye sets peer_left, a failed
   session's goodbye peer_ended (its 5-byte form sets peer_end_reason), and a
   spans packet peer_span_frame and peer_spans. */
bool recomp_netplay_decode(RecompNetplay *net, RecompRollbackSession *session,
    const uint8_t *packet, size_t size);

#ifdef __cplusplus
}
#endif

#endif
