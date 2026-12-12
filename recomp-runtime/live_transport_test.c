/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Synthetic test for live_transport.c: the guest's winsock/XNet transport
   thunks, the matchmaker's cookie and relay handling, per-peer punching and
   queueing, the session's receive log across a rewind, the type-9 drop, and a
   bound rollback RecompNetplay carrying real netplay packets.

   The transport is one instance per runner process, so the far
   side is a scripted pair of loopback sockets here: one stands in for
   tools/matchmaker.py, the other for the other player. Both speak the bytes a
   second runner would send (the "D2MM" framing netplay.c uses, "D2GD"
   datagrams, and recomp_netplay_encode's own packets), so the transport is
   driven the way live_client.c and the game drive it. */

#include "live_transport.h"

#include "netplay_wire.h"
#include "kernel_abi.h"
#include "live_backend.h"
#include "live_session.h"
#include "matchmaker_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* live_xapi.h declares this with the rest of the guest's thunks; it is
   declared here so the shared Live headers stay unchanged, as live_transport.c
   does. */
RecompFunction recomp_live_transport_lookup(uint32_t guest_address);

/* The guest's memory: enough for the buffers and stack the thunks are called
   with. Addresses here are synthetic, as in netplay_test.c. */
enum {
    GUEST_BASE = 0x00400000u,
    GUEST_BYTES = 0x00010000u,
    STACK_TOP = GUEST_BASE + 0x8000u,
    DATA = GUEST_BASE + 0x0100u,
    TO_ADDR = GUEST_BASE + 0x1000u,
    FROM = GUEST_BASE + 0x1040u,
    FROM_LENGTH = GUEST_BASE + 0x1060u,
    XNADDR = GUEST_BASE + 0x1100u,
    XNADDR_OUT = GUEST_BASE + 0x1180u,
    INADDR_OUT = GUEST_BASE + 0x1200u,
    KID_OUT = GUEST_BASE + 0x1240u,
    RANDOM_OUT = GUEST_BASE + 0x1280u,
    PORT_1000 = 1000u,
};
static uint8_t guest_ram[GUEST_BYTES];

RecompRuntime recomp_runtime;
/* No fast-RAM window in this synthetic map; every access uses recomp_memory. */
uint8_t *recomp_fast_ram;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= GUEST_BASE && address + width <= GUEST_BASE + GUEST_BYTES)
        return &guest_ram[address - GUEST_BASE];
    fprintf(stderr, "FAIL guest memory %08x+%zu\n", (unsigned)address, width);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

/* --- the backend live_xapi.c talks to, with the connect counter --- */
static const RecompLiveBackend *backend;
static unsigned connects;
static uint32_t connected_ina;

const RecompLiveBackend *recomp_live_backend(void)
{
    return backend;
}

void recomp_live_backend_set(const RecompLiveBackend *value)
{
    backend = value;
}

static uint32_t connect_log[16]; /* the players asked for, by connects modulo 16 */

static void connect_peer(void *self, uint32_t virtual_ina)
{
    (void)self;
    connect_log[connects % 16u] = virtual_ina;
    ++connects;
    connected_ina = virtual_ina;
}

/* --- the rollback session's frame state, which netplay_session.cpp owns --- */
static bool rollback_active;
static bool rollback_hidden;
static uint32_t rollback_frame;

bool recomp_live_rollback_active(void)
{
    return rollback_active;
}

bool recomp_live_rollback_hidden(void)
{
    return rollback_hidden;
}

uint32_t recomp_live_rollback_frame(void)
{
    return rollback_frame;
}

/* --- harness --- */
static int failures;

static void check(const char *name, bool passed)
{
    if (!passed) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

/* Pushes stdcall arguments and the return address, as the guest's CALL does,
   and reports EAX. ESP must come back where it started: every thunk is
   stdcall with the number of arguments its guest prototype has. */
static uint32_t call(RecompFunction function, const uint32_t *arguments, unsigned count)
{
    uint32_t esp = STACK_TOP;
    for (unsigned i = count; i > 0u; --i) {
        esp -= 4u;
        *recomp_memory_u32(esp) = arguments[i - 1u];
    }
    esp -= 4u;
    *recomp_memory_u32(esp) = 0u;
    recomp_runtime.registers.esp = esp;
    recomp_runtime.registers.eax = 0u;
    function();
    const bool balanced = recomp_runtime.registers.esp == STACK_TOP;
    if (!balanced) {
        fprintf(stderr, "FAIL stdcall cleanup for %u arguments\n", count);
        ++failures;
    }
    return recomp_runtime.registers.eax;
}

/* --- the two scripted sockets --- */
static SOCKET server_socket = INVALID_SOCKET;
static SOCKET peer_socket = INVALID_SOCKET;
/* A source that was never introduced and is not anyone's path. */
static SOCKET intruder_socket = INVALID_SOCKET;
/* The endpoint of a player whose direct path opens only after the relay. */
static SOCKET upgrade_socket = INVALID_SOCKET;

static bool bind_loopback(SOCKET *out, struct sockaddr_in *address)
{
    *out = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (*out == INVALID_SOCKET) return false;
    struct sockaddr_in local;
    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(*out, (const struct sockaddr *)&local, sizeof local) != 0) return false;
    SocketLength length = sizeof *address;
    return getsockname(*out, (struct sockaddr *)address, &length) == 0;
}

/* An IPv6 loopback socket and its address; false where the host has no IPv6. */
static bool bind_loopback6(SOCKET *out, struct sockaddr_in6 *address)
{
    *out = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (*out == INVALID_SOCKET) return false;
    struct sockaddr_in6 local;
    memset(&local, 0, sizeof local);
    local.sin6_family = AF_INET6;
    ((uint8_t *)&local.sin6_addr)[15] = 1u; /* ::1 */
    SocketLength length = sizeof *address;
    if (bind(*out, (const struct sockaddr *)&local, sizeof local) != 0 ||
        getsockname(*out, (struct sockaddr *)address, &length) != 0) {
        closesocket(*out);
        *out = INVALID_SOCKET;
        return false;
    }
    return true;
}

/* A datagram from either family's socket; from may be NULL. */
static int read_any(SOCKET handle, uint8_t *packet, size_t capacity, struct sockaddr *from, SocketLength length,
    unsigned milliseconds)
{
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(handle, &readable);
    struct timeval timeout;
    /* macOS refuses a tv_usec of a second or more (EINVAL), so split it. */
    timeout.tv_sec = (long)(milliseconds / 1000u);
    timeout.tv_usec = (long)(milliseconds % 1000u) * 1000L;
    if (select((int)handle + 1, &readable, NULL, NULL, &timeout) <= 0) return -1;
    return (int)recvfrom(handle, (char *)packet, (int)capacity, 0, from, from != NULL ? &length : NULL);
}

static int read_socket(SOCKET handle, uint8_t *packet, size_t capacity, struct sockaddr_in *from,
    unsigned milliseconds)
{
    return read_any(handle, packet, capacity, (struct sockaddr *)from, sizeof *from, milliseconds);
}

static void send_any(SOCKET handle, const struct sockaddr *to, SocketLength length, const uint8_t *packet,
    size_t size)
{
    (void)sendto(handle, (const char *)packet, (int)size, 0, to, length);
    /* macOS delivers loopback datagrams a moment later, and the transport's
       pump reads without waiting. Wait (100 ms at most) until the transport's
       socket has something to read. Windows and Linux deliver a loopback
       datagram before sendto returns, so that proves each of a run of sends;
       macOS proves only the first, and no portable call counts queued
       datagrams, so there each send also gives its own datagram 2 ms:
       shortcut: timing, not proof; raise it if macOS CI drops a datagram sent
       right after another. */
    (void)recomp_live_transport_wait_readable(100u);
#ifdef __APPLE__
    usleep(2000);
#endif
}

static void send_socket(SOCKET handle, const struct sockaddr_in *to, const uint8_t *packet, size_t size)
{
    send_any(handle, (const struct sockaddr *)to, sizeof *to, packet, size);
}

/* How long a check that nothing was sent waits. Loopback delivers before
   sendto returns on Windows and Linux; a late macOS datagram would only make
   such a check pass, never fail. */
enum { QUIET_MS = 10u };

/* The matchmaker's name lookup, held until the test opens its gate, then
   loopback or a failure. It runs on the lookup thread, so the values it
   shares with main are atomic. */
#ifdef _WIN32
static volatile LONG lookups, lookup_fails, lookup_gate;
static int lookups_seen(void) { return (int)InterlockedCompareExchange(&lookups, 0, 0); }
static void fail_lookups(bool fail) { InterlockedExchange(&lookup_fails, fail ? 1 : 0); }
static bool lookup_fails_now(void) { return InterlockedCompareExchange(&lookup_fails, 0, 0) != 0; }
static void open_gate(bool open) { InterlockedExchange(&lookup_gate, open ? 1 : 0); }
static bool gate_open(void) { return InterlockedCompareExchange(&lookup_gate, 0, 0) != 0; }
#else
#include <stdatomic.h>
static atomic_int lookups;
static atomic_bool lookup_fails, lookup_gate;
static int lookups_seen(void) { return atomic_load(&lookups); }
static void fail_lookups(bool fail) { atomic_store(&lookup_fails, fail); }
static bool lookup_fails_now(void) { return atomic_load(&lookup_fails); }
static void open_gate(bool open) { atomic_store(&lookup_gate, open); }
static bool gate_open(void) { return atomic_load(&lookup_gate); }
#endif

static void nap_ms(unsigned milliseconds)
{
#ifdef _WIN32
    Sleep(milliseconds);
#else
    usleep(milliseconds * 1000u);
#endif
}

static bool slow_resolver(const char *host, RecompNetAddr *address)
{
    (void)host;
    /* Gives up after 5 s so a test that fails still ends. */
    for (unsigned waited = 0u; !gate_open() && waited < 5000u; ++waited) nap_ms(1u);
    *address = recomp_net_addr_from_ipv4(htonl(0x7f000001u), 0u);
#ifdef _WIN32
    InterlockedIncrement(&lookups);
#else
    atomic_fetch_add(&lookups, 1);
#endif
    return !lookup_fails_now();
}

/* Waits up to 3 s for the resolver to have run this many times. */
static int lookups_after_wait(int count)
{
    const uint64_t until = netplay_now_ms() + 3000u;
    while (lookups_seen() < count && netplay_now_ms() < until) {
    }
    return lookups_seen();
}

/* Lets the transport's millisecond clock move on, so two sends are told apart. */
static void spin_ms(uint64_t milliseconds)
{
    const uint64_t until = netplay_now_ms() + milliseconds;
    while (netplay_now_ms() < until) {
    }
}

enum { GUEST_HEADER = 11u };

static size_t match_request(uint8_t *out, uint8_t kind, uint32_t id)
{
    memset(out, 0, MATCH_ASKED + 4u);
    memcpy(out, "D2MM", 4u);
    out[4] = 2u;
    out[5] = kind;
    out[MATCH_ASKED] = (uint8_t)(id >> 24);
    out[MATCH_ASKED + 1u] = (uint8_t)(id >> 16);
    out[MATCH_ASKED + 2u] = (uint8_t)(id >> 8);
    out[MATCH_ASKED + 3u] = (uint8_t)id;
    return MATCH_ASKED + 4u;
}

static size_t match_answer(uint8_t *out, uint8_t kind, const uint8_t nonce[8], uint32_t value)
{
    /* An answer carries the nonce, then its body: no cookie. */
    memset(out, 0, 6u + 8u + 4u);
    memcpy(out, "D2MM", 4u);
    out[4] = 2u;
    out[5] = kind;
    memcpy(out + 6u, nonce, 8u);
    out[14] = (uint8_t)(value >> 24);
    out[15] = (uint8_t)(value >> 16);
    out[16] = (uint8_t)(value >> 8);
    out[17] = (uint8_t)value;
    return 6u + 8u + 4u;
}

static size_t match_cookie(uint8_t *out, const uint8_t nonce[8], const uint8_t cookie[8])
{
    memset(out, 0, MATCH_ASKED);
    memcpy(out, "D2MM", 4u);
    out[4] = 2u;
    out[5] = MATCH_COOKIE;
    memcpy(out + 6u, nonce, 8u);
    memcpy(out + 14u, cookie, 8u);
    return MATCH_ASKED;
}

/* What the server forwards: its header, the destination's nonce, then the
   guest datagram (no cookie: that is a request field). */
static size_t match_relay(uint8_t *out, const uint8_t nonce[8], const uint8_t *body, size_t size)
{
    memcpy(out, "D2MM", 4u);
    out[4] = 2u;
    out[5] = MATCH_RELAY;
    memcpy(out + 6u, nonce, 8u);
    memcpy(out + 14u, body, size);
    return 14u + size;
}

/* What the server forwards for MATCH_SEARCH_QOS: its header, the
   destination's nonce, the other player's virtual address, then the body. */
static size_t match_search_qos(uint8_t *out, const uint8_t nonce[8], uint32_t virtual_ina, const uint8_t body[5])
{
    memcpy(out, "D2MM", 4u);
    out[4] = 2u;
    out[5] = MATCH_SEARCH_QOS;
    memcpy(out + 6u, nonce, 8u);
    memcpy(out + 14u, &virtual_ina, 4u);
    memcpy(out + 18u, body, 5u);
    return 23u;
}

/* A virtual address in network order, as the number the matchmaker's LOGGED
   answer and LPEER spell it (10.0.0.1 is 0x0a000001): the octets in memory
   order, whatever the host. */
static uint32_t net_ina(uint32_t number)
{
    const uint8_t bytes[4] = {(uint8_t)(number >> 24), (uint8_t)(number >> 16), (uint8_t)(number >> 8),
        (uint8_t)number};
    uint32_t value;
    memcpy(&value, bytes, sizeof value);
    return value;
}

/* The guest datagram a second runner's transport would put on the wire. */
static size_t guest_wire(uint8_t *out, uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size)
{
    memcpy(out, "D2GD", 4u);
    out[4] = 1u;
    memcpy(out + 5u, &virtual_ina, 4u); /* network order, as the transport sends it */
    memcpy(out + 9u, &port, 2u);
    if (size != 0u) memcpy(out + GUEST_HEADER, data, size);
    return GUEST_HEADER + size;
}

/* A punch a second runner's transport would send: kind 2, then the pair
   token, and a ninth byte of 1 when it answers a punch. */
static size_t punch_wire(uint8_t *out, uint32_t virtual_ina, uint16_t port, const uint8_t token[8])
{
    const size_t size = guest_wire(out, virtual_ina, port, token, 8u);
    out[4] = 2u;
    return size;
}

/* The kind of the last datagram parse_guest read: 1 a game datagram, 2 a punch. */
static uint8_t parsed_kind;

/* A client-to-server LIVE_RELAY (kind 34): destination, then the guest
   datagram the sender would have put on the direct path. */
static bool parse_guest(const uint8_t *packet, size_t size, uint32_t *virtual_ina, uint16_t *port,
    const uint8_t **payload, size_t *payload_size);

static bool parse_live_relay(const uint8_t *packet, size_t size, uint32_t *destination, uint32_t *virtual_ina,
    uint16_t *port, const uint8_t **payload, size_t *payload_size)
{
    if (size < MATCH_ASKED + 4u + GUEST_HEADER || memcmp(packet, "D2MM", 4u) != 0 || packet[4] != 2u ||
        packet[5] != MATCH_LIVE_RELAY)
        return false;
    const uint8_t *body = packet + MATCH_ASKED;
    memcpy(destination, body, 4u);
    return parse_guest(body + 4u, size - MATCH_ASKED - 4u, virtual_ina, port, payload, payload_size);
}

/* The next relayed game datagram the server gets, past the relayed punches a
   switch to the relay sends first. */
static int read_relayed(SOCKET handle, uint8_t *packet, size_t capacity, struct sockaddr_in *from)
{
    for (;;) {
        const int size = read_socket(handle, packet, capacity, from, 1000u);
        uint32_t destination = 0u, virtual_ina = 0u;
        uint16_t port = 0u;
        const uint8_t *payload = NULL;
        size_t payload_size = 0u;
        if (size <= 0 || !parse_live_relay(packet, (size_t)size, &destination, &virtual_ina, &port, &payload,
                &payload_size) || parsed_kind != 2u)
            return size;
    }
}

/* One "D2GD" the transport sent: its sender, port and payload. */
static bool parse_guest(const uint8_t *packet, size_t size, uint32_t *virtual_ina, uint16_t *port,
    const uint8_t **payload, size_t *payload_size)
{
    if (size < GUEST_HEADER || memcmp(packet, "D2GD", 4u) != 0 ||
        (packet[4] != 1u && packet[4] != 2u && packet[4] != 3u && packet[4] != 4u))
        return false;
    parsed_kind = packet[4];
    memcpy(virtual_ina, packet + 5u, 4u);
    memcpy(port, packet + 9u, 2u);
    *payload = packet + GUEST_HEADER;
    *payload_size = size - GUEST_HEADER;
    return true;
}

/* This socket's nonce, which a matchmaker request carries. */
static const uint8_t SOCKET_NONCE[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};

/* A path to the peer exists: a token-checked punch marks it heard, a relayed route needs none. */
static bool reachable(uint32_t virtual_ina)
{
    return recomp_live_transport_heard(virtual_ina) || recomp_live_transport_relay(virtual_ina);
}
/* The pair token the matchmaker hands both players of one pairing in LPEER,
   which their punches repeat. */
static const uint8_t PAIR_TOKEN[8] = {8u, 7u, 6u, 5u, 4u, 3u, 2u, 1u};
/* The pair token of the player whose endpoint nobody answers. */
static const uint8_t RELAY_TOKEN[8] = {33u, 34u, 35u, 36u, 37u, 38u, 39u, 40u};
/* The pair token of the player whose direct path opens late. */
static const uint8_t UPGRADE_TOKEN[8] = {41u, 42u, 43u, 44u, 45u, 46u, 47u, 48u};
/* The server's proof of this socket's address; the transport must store it and
   carry it on every later request. */
static const uint8_t COOKIE[8] = {9u, 8u, 7u, 6u, 5u, 4u, 3u, 2u};

static uint8_t handler_packet[1400];
static size_t handler_size;
static unsigned handler_count;

static void on_server(const uint8_t *packet, size_t size)
{
    ++handler_count;
    handler_size = size < sizeof handler_packet ? size : sizeof handler_packet;
    memcpy(handler_packet, packet, handler_size);
}

/* --- the transport's guest side, as the game calls it --- */
static int guest_read(uint8_t *data, size_t capacity, uint32_t *virtual_ina, uint16_t *port)
{
    return recomp_live_transport_guest_receive(data, capacity, virtual_ina, port);
}

/* The game datagrams recvfrom passes, as the game's senders build them, and
   the shapes its handlers would read past their buffers. */
static void check_game_datagrams(void)
{
    uint8_t d[0x400];
    memset(d, 0, sizeof d);
    check("an empty type 3 passes", (d[2] = 3u, recomp_live_game_datagram_ok(d, 3u)));
    check("a type 3 with a body is dropped", !recomp_live_game_datagram_ok(d, 4u));
    check("a type 17 join refusal passes", (d[2] = 17u, recomp_live_game_datagram_ok(d, 3u)));
    check("a type 17 join refusal with a body is dropped", !recomp_live_game_datagram_ok(d, 4u));
    check("a header alone is dropped", !recomp_live_game_datagram_ok(d, 2u));
    check("type 4 has no handler", (d[2] = 4u, !recomp_live_game_datagram_ok(d, 3u)));
    check("type 22 has no handler", (d[2] = 22u, !recomp_live_game_datagram_ok(d, 3u)));

    memset(d, 0, sizeof d);
    d[2] = 0u;
    memcpy(d + 3u, "player", 7u);
    check("a join passes", recomp_live_game_datagram_ok(d, 0x3cu));
    memset(d + 3u, 'A', 16u);
    check("a join whose name runs on is dropped", !recomp_live_game_datagram_ok(d, 0x3cu));
    memset(d + 3u, 0, 16u);
    memset(d + 0x13u, 'A', 32u);
    check("a join whose wide name runs on is dropped", !recomp_live_game_datagram_ok(d, 0x3cu));

    /* The player list: a count, then that many 0x5e-byte slots. */
    memset(d, 0, sizeof d);
    d[2] = 10u;
    d[3] = 8u;
    check("eight players pass", recomp_live_game_datagram_ok(d, 8u + 8u * 0x5eu));
    d[3] = 9u;
    check("nine players are dropped", !recomp_live_game_datagram_ok(d, 8u + 9u * 0x5eu));
    d[3] = 2u;
    check("a count the length disagrees with is dropped", !recomp_live_game_datagram_ok(d, 8u + 3u * 0x5eu));
    memset(d + 8u + 0x5eu + 0x2cu, 'A', 16u);
    check("a slot whose name runs on is dropped", !recomp_live_game_datagram_ok(d, 8u + 2u * 0x5eu));
    memset(d, 0, sizeof d);
    d[2] = 12u;
    d[0x1b] = 1u;
    check("a session key and one player pass", recomp_live_game_datagram_ok(d, 0x20u + 0x5eu));
    d[0x1b] = 200u;
    check("a session key with 200 players is dropped", !recomp_live_game_datagram_ok(d, 0x329u));
    memset(d, 0, sizeof d);
    d[2] = 2u;
    d[0x34] = 1u;
    check("a joined session passes", recomp_live_game_datagram_ok(d, 0x39u + 0x5eu));
    memset(d + 3u, 'A', 34u);
    check("a session name that runs on is dropped", !recomp_live_game_datagram_ok(d, 0x39u + 0x5eu));
    memset(d, 0, sizeof d);
    d[2] = 14u;
    memset(d + 3u, 'A', 34u);
    check("a settings name that runs on is dropped", !recomp_live_game_datagram_ok(d, 0x34u));

    /* Type 15: a handler index into a 12-entry table, and its payload. */
    memset(d, 0, sizeof d);
    d[2] = 15u;
    d[0x13] = 0x14u;
    check("character select passes", recomp_live_game_datagram_ok(d, 0x15u + 0x14u));
    d[0x13] = 0u;
    check("an empty character select (not chosen yet) is dropped", !recomp_live_game_datagram_ok(d, 0x15u));
    check("an empty character select is an expected drop", recomp_live_game_datagram_expected_drop(d, 0x15u));
    check("a character select is not an expected drop", !recomp_live_game_datagram_expected_drop(d, 0x15u + 0x14u));
    d[0x13] = 0x14u;
    check("a payload the length disagrees with is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x15u));
    check("a payload the length disagrees with is not an expected drop", !recomp_live_game_datagram_expected_drop(d, 0x15u));
    d[3] = 12u;
    check("handler 12 is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x14u));
    d[3] = 0x41u; d[6] = 0x40u; /* the table index an attacker would aim elsewhere */
    check("a far handler is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x14u));
    d[6] = 0u;
    d[3] = 4u;
    d[0x13] = 0x54u + 0x1du;
    check("match settings with a stage's state pass", recomp_live_game_datagram_ok(d, 0x15u + 0x54u + 0x1du));
    d[0x13] = 0x40u;
    check("match settings too short to hold their own are dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x40u));
    d[0x13] = 0x54u + 0x1eu;
    check("a stage's state past 0x1d bytes is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x54u + 0x1eu));
    d[0x13] = 0u;
    check("empty match settings are dropped", !recomp_live_game_datagram_ok(d, 0x15u));
    check("empty match settings are not an expected drop", !recomp_live_game_datagram_expected_drop(d, 0x15u));
    d[3] = 5u;
    check("an empty settings answer (not ready) is dropped", !recomp_live_game_datagram_ok(d, 0x15u));
    check("an empty settings answer is an expected drop", recomp_live_game_datagram_expected_drop(d, 0x15u));
    d[0x13] = 0x16u;
    check("a settings answer passes", recomp_live_game_datagram_ok(d, 0x15u + 0x16u));
    d[0x13] = 0x15u;
    check("a settings answer of another size is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x15u));
    /* Builders: the game never sends their indexes. */
    d[0x13] = 0u;
    for (uint8_t handler = 6u; handler < 12u; ++handler) {
        d[3] = handler;
        check("a builder index is dropped", !recomp_live_game_datagram_ok(d, 0x15u));
    }
    d[3] = 10u;
    d[0x13] = 0x54u;
    check("a match-settings builder index with a payload is dropped", !recomp_live_game_datagram_ok(d, 0x15u + 0x54u));

    /* Type 9: the batch that starts lockstep names frames and delay. */
    memset(d, 0, sizeof d);
    d[2] = 9u;
    check("a lockstep batch passes", recomp_live_game_datagram_ok(d, 0xfu + 2u * 20u));
    check("five frames a batch are dropped", !recomp_live_game_datagram_ok(d, 0xfu + 5u * 20u));
    memset(d + 3u + 8u, 0xff, 4u);
    d[3u + 0x10u] = 2u;
    d[3u + 0x11u] = 3u;
    check("a lockstep start passes", recomp_live_game_datagram_ok(d, 0xfu + 2u * 20u));
    d[3u + 0x10u] = 255u;
    check("a start with 255 frames is dropped", !recomp_live_game_datagram_ok(d, 0xfu + 2u * 20u));
    d[3u + 0x10u] = 2u;
    d[3u + 0x11u] = 200u;
    check("a start with a 200-batch delay is dropped", !recomp_live_game_datagram_ok(d, 0xfu + 2u * 20u));

    memset(d, 0, sizeof d);
    d[2] = 7u;
    d[3] = 3u;
    check("three 10-byte records pass", recomp_live_game_datagram_ok(d, 4u + 30u));
    check("a record count the length disagrees with is dropped", !recomp_live_game_datagram_ok(d, 4u + 20u));
    d[2] = 21u;
    check("a recent player's record passes", recomp_live_game_datagram_ok(d, 0x60u));
    memset(d + 0x32u, 'A', 32u);
    check("a recent player whose wide name runs on is dropped", !recomp_live_game_datagram_ok(d, 0x60u));
    memset(d, 0, sizeof d);
    /* Type 16: online_send_msg10 sends its record from byte 3, and the
       record's length at 0x17 counts all of it. */
    d[2] = 16u;
    d[0x17] = 0x19u;
    check("a match message passes", recomp_live_game_datagram_ok(d, 3u + 0x19u));
    check("a match message the length disagrees with is dropped", !recomp_live_game_datagram_ok(d, 3u + 0x1au));
    d[0x13] = 5u; d[0x16] = 0x80u; /* subtype 5 with its high flag */
    d[0x17] = 0x9du; d[0x18] = 0x01u;
    check("a whole batch record passes", recomp_live_game_datagram_ok(d, 3u + 0x19du));
    d[0x17] = 0x19u; d[0x18] = 0u;
    check("a batch record shorter than its subtype's is dropped", !recomp_live_game_datagram_ok(d, 3u + 0x19u));
    d[0x13] = 2u; d[0x16] = 0u;
    d[0x17] = 0x1du; d[0x19] = 1u;
    check("a length with a high half is dropped", !recomp_live_game_datagram_ok(d, 3u + 0x1du));
    d[0x19] = 0u;
    check("a settings record passes", recomp_live_game_datagram_ok(d, 3u + 0x1du));
    d[0x13] = 11u;
    d[0x17] = 0x18u;
    check("an unknown subtype's bare header passes", recomp_live_game_datagram_ok(d, 3u + 0x18u));
    d[0x17] = 0x15u;
    check("a record shorter than its header is dropped", !recomp_live_game_datagram_ok(d, 3u + 0x15u));
    d[2] = 3u;
    check("more than the game's buffer is dropped", !recomp_live_game_datagram_ok(d, 0x32au));
}

/* The next packet at this socket is this game datagram. */
static bool reads_datagram(SOCKET handle, const uint8_t *data, size_t size)
{
    uint8_t packet[256];
    struct sockaddr_in source;
    return read_socket(handle, packet, sizeof packet, &source, 1000u) == (int)(GUEST_HEADER + size) &&
        packet[4] == 1u && memcmp(packet + GUEST_HEADER, data, size) == 0;
}

/* The Live log's per-type counts. */
static void check_type_counts(void)
{
    uint32_t counts[23];
    char text[64];
    memset(counts, 0, sizeof counts);
    recomp_live_format_type_counts(text, sizeof text, counts, 23u);
    check("no datagrams read as none", strcmp(text, "none") == 0);
    counts[9] = 600u;
    counts[22] = 3u;
    counts[0] = 1u;
    const size_t length = recomp_live_format_type_counts(text, sizeof text, counts, 23u);
    check("the counts read type by type, the last slot as ?", strcmp(text, "0x1 9x600 ?x3") == 0);
    check("the length is the text's", length == strlen(text));
    char tight[6];
    recomp_live_format_type_counts(tight, sizeof tight, counts, 23u);
    check("a short buffer stays terminated", strlen(tight) < sizeof tight);
}

int main(void)
{
    check_game_datagrams();
    check_type_counts();
#ifdef _WIN32
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        fprintf(stderr, "FAIL winsock\n");
        return 1;
    }
#endif
    /* Virtual addresses are 10.x.y.z in network order, as the guest holds
       them; net_ina spells one from the matchmaker's number. */
    const uint32_t ina_a = net_ina(0x0a000001u); /* 10.0.0.1, this runner */
    const uint32_t ina_b = net_ina(0x0a000002u); /* the other player */
    const uint32_t ina_c = net_ina(0x0a000003u); /* a relayed player */
    const uint32_t ina_d = net_ina(0x0a000004u); /* an endpoint nobody answers */
    const uint32_t ina_e = net_ina(0x0a000005u); /* no endpoint at all */
    const uint32_t ina_f = net_ina(0x0a000006u); /* an address nobody introduced */
    const uint32_t ina_g = net_ina(0x0a000007u); /* re-paired while this side missed the LPEER */
    const uint32_t ina_h = net_ina(0x0a000008u); /* a relayed player whose direct path opens late */

    struct sockaddr_in server_address, peer_address, client_endpoint, intruder_address, upgrade_address;
    memset(&client_endpoint, 0, sizeof client_endpoint);
    if (!bind_loopback(&server_socket, &server_address) || !bind_loopback(&peer_socket, &peer_address) ||
        !bind_loopback(&intruder_socket, &intruder_address) || !bind_loopback(&upgrade_socket, &upgrade_address)) {
        fprintf(stderr, "FAIL loopback sockets\n");
        return 1;
    }
    {
        const uint8_t ten_0_0_1[4] = {10u, 0u, 0u, 1u};
        check("a virtual address is its octets in order", memcmp(&ina_a, ten_0_0_1, 4u) == 0);
    }
    /* What live_xapi.c would install: a backend whose only Live-to-transport
       call occurs here, the pairing request. */
    static RecompLiveBackend fake_backend;
    fake_backend.connect = connect_peer;
    recomp_live_backend_set(&fake_backend);

    /* --- open, and the matchmaker's cookie handling --- */
    /* A caller may register its handler and address before the socket exists;
       opening must keep both. */
    recomp_live_transport_set_server_handler(on_server);
    recomp_live_transport_set_local(ina_a);
    check("transport opens", recomp_live_transport_open("127.0.0.1", ntohs(server_address.sin_port)));
    /* The game's socket and bind: one UDP socket on port 1000. */
    uint32_t args[6];
    args[0] = 2u; args[1] = 2u; args[2] = 0u;
    check("socket returns the guest handle", call(recomp_live_transport_lookup(0x00381019u), args, 3u) == 0x100u);
    uint8_t *name = recomp_memory(TO_ADDR, 16u);
    memset(name, 0, 16u);
    name[0] = 2u;
    const uint16_t port_1000 = htons(PORT_1000);
    memcpy(name + 2u, &port_1000, 2u);
    args[0] = 0x100u; args[1] = TO_ADDR; args[2] = 16u;
    check("bind", call(recomp_live_transport_lookup(0x00381054u), args, 3u) == 0u);

    uint8_t packet[1400];
    /* Opening only stores the server: nothing binds or goes out before the
       first request, so a player who never logs on meets no firewall prompt. */
    recomp_live_transport_pump(netplay_now_ms());
    check("a guest send before the first request is refused",
        recomp_live_transport_guest_send(ina_b, port_1000, (const uint8_t *)"early", 5u) < 0 && connects == 0u);
    check("opening sends nothing", read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);
    uint8_t request[MATCH_ASKED + 4u];
    const size_t request_size = match_request(request, 12u, 1u);
    memcpy(request + 6u, SOCKET_NONCE, sizeof SOCKET_NONCE); /* the client writes its nonce; the transport overwrites both */
    recomp_live_transport_send_server(request, request_size);
    int size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
    check("the matchmaker hears the request", size == (int)request_size && memcmp(packet, "D2MM", 4u) == 0 &&
        packet[5] == 12u && packet[MATCH_ASKED + 3u] == 1u);
    uint8_t nonce[8];
    memcpy(nonce, packet + 6u, sizeof nonce);
    {
        uint32_t lan_address = 1u;
        uint16_t lan_port = 1u;
        check("a loopback route names no LAN endpoint", !recomp_live_transport_local_endpoint(&lan_address,
            &lan_port) && lan_address == 0u && lan_port == 0u);
    }
    bool cookie_zero = true;
    for (unsigned i = 0u; i < 8u; ++i) cookie_zero = cookie_zero && packet[14u + i] == 0u;
    check("no cookie before the server sends one", cookie_zero);

    /* The server drops the first request for want of a cookie; the transport
       stores it and says the request again with it. */
    const size_t cookie_size = match_cookie(packet, nonce, COOKIE);
    send_socket(server_socket, &client_endpoint, packet, cookie_size);
    recomp_live_transport_pump(netplay_now_ms());
    size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
    check("the request comes again with the cookie", size == (int)request_size &&
        memcmp(packet + 14u, COOKIE, 8u) == 0 && memcmp(packet + 6u, nonce, 8u) == 0);

    /* An answer for the Live client, and a forged one without the nonce. */
    size = (int)match_answer(packet, LIVE_DONE, nonce, 0u);
    send_socket(server_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("the server handler sees the answer", handler_count == 1u && handler_size == (size_t)size &&
        handler_packet[5] == LIVE_DONE);
    uint8_t forged[8];
    memcpy(forged, nonce, sizeof forged);
    forged[0] ^= 0xffu;
    size = (int)match_answer(packet, LIVE_DONE, forged, 0u);
    send_socket(server_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("an answer without the nonce is dropped", handler_count == 1u);

    /* --- a datagram to a player with no route is queued, and asks for a pairing --- */
    check("first send is taken", recomp_live_transport_guest_send(ina_b, port_1000, (const uint8_t *)"queued", 6u) == 6);
    /* A rollback packet waiting for the route belongs to the session that sent
       it; a new session drops it and keeps the game's datagram. */
    check("a rollback packet is queued too", recomp_live_transport_guest_send(ina_b, port_1000,
        (const uint8_t *)"D2R2old", 7u) == 7);
    recomp_live_transport_session_begin();
    check("the backend is asked to pair once", connects == 1u && connected_ina == ina_b);
    check("not reachable while queued", !reachable(ina_b));
    recomp_live_transport_pump(netplay_now_ms());
    struct sockaddr_in source;
    check("nothing reaches an unintroduced peer", read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

    /* The matchmaker's LPEER: punch to the endpoint it saw, carrying the pair
       token both players were given so only this pairing's punch counts. */
    RecompLivePeerIntro intro;
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_b;
    intro.public_endpoint = recomp_net_addr_from_ipv4(peer_address.sin_addr.s_addr, peer_address.sin_port);
    memcpy(intro.token, PAIR_TOKEN, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    check("still punching after LPEER", !reachable(ina_b));
    recomp_live_transport_pump(netplay_now_ms() + 1000u);
    uint32_t from_ina = 0u;
    uint16_t from_port = 0u;
    const uint8_t *payload = NULL;
    size_t payload_size = 0u;
    uint8_t data[1200];
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("the punch names this player", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port,
        &payload, &payload_size) && from_ina == ina_a && payload_size == 8u && parsed_kind == 2u &&
        memcmp(payload, PAIR_TOKEN, sizeof PAIR_TOKEN) == 0);
    check("and sends its address as 10.0.0.1 on the wire", size > 8 && packet[5] == 10u && packet[6] == 0u &&
        packet[7] == 0u && packet[8] == 1u);

    /* The same introduction again says nothing new: a punch already under way
       must not start over (the next one is due 100 ms after the last). */
    recomp_live_transport_peer(&intro);
    recomp_live_transport_pump(netplay_now_ms() + 1000u);
    check("an identical LPEER does not restart the punch",
        read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

    /* A punch carrying another pairing's token proves nothing. */
    size = (int)punch_wire(packet, ina_b, port_1000, SOCKET_NONCE);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms() + 1000u);
    check("a punch with another pairing's token does not connect", !reachable(ina_b));
    /* 50 ms: on macOS the transport's punches land a moment after it sends them. */
    while (read_socket(peer_socket, packet, sizeof packet, &source, 50u) > 0) {
    }

    /* The peer's own punch proves the path, and the queued datagram goes out once. */
    size = (int)punch_wire(packet, ina_b, port_1000, PAIR_TOKEN);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms() + 2000u);
    check("the peer is reachable after its punch", reachable(ina_b));
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("its punch is answered with the pair token", size > 0 && parse_guest(packet, (size_t)size, &from_ina,
        &from_port, &payload, &payload_size) && payload_size == 9u && memcmp(payload, PAIR_TOKEN, 8u) == 0 &&
        payload[8] == 1u && parsed_kind == 2u);
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("the queued datagram arrives once", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port,
        &payload, &payload_size) && memcmp(payload, "queued", 6u) == 0 && payload_size == 6u && parsed_kind == 1u);
    check("the last session's rollback packet does not follow",
        read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

    /* The kind, not the bytes, tells a punch from the game's own datagram: an
       8-byte game datagram equal to the token still reaches the game, and a
       punch never does. */
    size = (int)guest_wire(packet, ina_b, port_1000, PAIR_TOKEN, sizeof PAIR_TOKEN);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("a game datagram like a punch reaches the game", guest_read(data, sizeof data, &from_ina, &from_port) == 8 &&
        memcmp(data, PAIR_TOKEN, 8u) == 0);
    size = (int)punch_wire(packet, ina_b, port_1000, PAIR_TOKEN);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("a punch never reaches the game", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    while (read_socket(peer_socket, packet, sizeof packet, &source, 50u) > 0) { /* its answer */
    }

    /* --- QoS probes on the direct path --- */
    const uint64_t qos_t0 = netplay_now_ms() + 100u;
    {
        uint32_t qos_inas[2] = {ina_b, 0u};
        RecompLiveQosEntry qos[2];
        bool qos_done = false;
        check("qos starts", recomp_live_transport_qos_start(0u, qos_inas, 2u));
        recomp_live_transport_pump(qos_t0);
        check("qos probes are pending", recomp_live_transport_qos_results(0u, qos, 2u, &qos_done) == 2u &&
            qos[0].state == RECOMP_LIVE_QOS_PENDING && !qos_done);
        check("a placeholder address keeps the shipped 50 ms", qos[1].state == RECOMP_LIVE_QOS_FALLBACK &&
            qos[1].probes_sent == 0u && qos[1].rtt_min_ms == 50u && qos[1].rtt_med_ms == 50u);
        for (unsigned i = 0u; i < 5u; ++i) {
            if (i != 0u) recomp_live_transport_pump(qos_t0 + (uint64_t)i * 100u);
            size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
            check("a qos probe reaches the peer", size > 0 && parse_guest(packet, (size_t)size, &from_ina,
                &from_port, &payload, &payload_size) && parsed_kind == 3u && payload_size == 5u &&
                payload[4] == 0u);
            if (size <= 0) break;
            uint8_t answer[5];
            memcpy(answer, payload, sizeof answer);
            answer[4] |= 1u;
            size = (int)guest_wire(packet, ina_b, port_1000, answer, sizeof answer);
            packet[4] = 3u;
            send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
            recomp_live_transport_pump(qos_t0 + (uint64_t)i * 100u + 50u);
        }
        check("qos measures the direct path", recomp_live_transport_qos_results(0u, qos, 2u, &qos_done) == 2u &&
            qos[0].state == RECOMP_LIVE_QOS_ANSWERED && qos_done && qos[0].probes_sent == 5u &&
            qos[0].probes_received == 5u && qos[0].rtt_min_ms == 50u && qos[0].rtt_med_ms == 50u);
        recomp_live_transport_qos_stop(0u);
    }

    /* --- host Opus voice (kind 4) beside the game's own (type 7) --- */
    {
        const uint8_t game_voice[6] = {0x01u, 0x00u, 7u, 0xaau, 0xbbu, 0xccu};
        const uint8_t game_other[4] = {0x01u, 0x00u, 3u, 0x00u};
        const uint8_t hello[3] = {1u, 0u, 0u};
        const uint8_t hello_reply[3] = {1u, 0u, 1u};
        const uint8_t frame[7] = {1u, 0u, 1u, 'o', 'p', 'u', 's'};
        uint8_t voice[64];
        uint32_t voice_ina = 0u;
        const uint64_t t0 = netplay_now_ms() + 5000u;
        while (read_socket(peer_socket, packet, sizeof packet, &source, 50u) > 0) {
        }
        /* Off (no Opus engine): a kind 4 is dropped and the game's voice crosses. */
        size = (int)guest_wire(packet, ina_b, port_1000, frame, sizeof frame);
        packet[4] = 4u;
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(t0);
        check("voice off: a peer's Opus frame is dropped", !recomp_live_transport_peer_opus(ina_b) &&
            recomp_live_transport_voice_receive(&voice_ina, voice, sizeof voice) < 0);
        check("voice off: nothing sends Opus", !recomp_live_transport_voice_send(ina_b, frame, sizeof frame));
        check("voice off: the game's voice goes out", recomp_live_transport_guest_send(ina_b, port_1000, game_voice,
            sizeof game_voice) == (int)sizeof game_voice && (size = read_socket(peer_socket, packet, sizeof packet,
            &source, 1000u)) > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload, &payload_size) &&
            parsed_kind == 1u && payload[2] == 7u);

        /* On: the next pump offers Opus with a bodiless HELLO, every 2 s until answered. */
        recomp_live_transport_set_voice_opus(true);
        recomp_live_transport_pump(t0 + 10u);
        size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
        check("a HELLO offers Opus to the peer", size == (int)(GUEST_HEADER + 3u) && packet[4] == 4u &&
            memcmp(packet + GUEST_HEADER, hello, sizeof hello) == 0);
        recomp_live_transport_pump(t0 + 1000u);
        check("the HELLO waits 2 s", read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        recomp_live_transport_pump(t0 + 2010u);
        size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
        check("an unanswered HELLO repeats", size == (int)(GUEST_HEADER + 3u) && packet[4] == 4u);
        check("before an answer the game's voice still goes out", recomp_live_transport_guest_send(ina_b, port_1000,
            game_voice, sizeof game_voice) == (int)sizeof game_voice &&
            read_socket(peer_socket, packet, sizeof packet, &source, 1000u) > 0 && packet[4] == 1u);

        /* A kind 4 from anywhere but the peer's path proves nothing. */
        size = (int)guest_wire(packet, ina_b, port_1000, hello, sizeof hello);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(t0 + 2020u);
        check("an off-path HELLO is ignored", !recomp_live_transport_peer_opus(ina_b));
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(t0 + 2030u);
        check("the peer's HELLO makes it an Opus peer", recomp_live_transport_peer_opus(ina_b) &&
            recomp_live_transport_voice_receive(&voice_ina, voice, sizeof voice) < 0);
        check("the peer's HELLO is answered at once", (size = read_socket(peer_socket, packet, sizeof packet,
            &source, 1000u)) == (int)(GUEST_HEADER + 3u) && packet[4] == 4u &&
            memcmp(packet + GUEST_HEADER, hello_reply, sizeof hello_reply) == 0);
        recomp_live_transport_pump(t0 + 4100u);
        check("an answered peer gets no more HELLOs",
            read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

        /* Its frames queue for the voice engine, never the game. */
        size = (int)guest_wire(packet, ina_b, port_1000, frame, sizeof frame);
        packet[4] = 4u;
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(t0 + 4110u);
        check("an Opus frame reaches the voice engine", recomp_live_transport_voice_receive(&voice_ina, voice,
            sizeof voice) == (int)sizeof frame && voice_ina == ina_b && memcmp(voice, frame, sizeof frame) == 0);
        check("and not the game", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
        check("the voice engine's frame goes out as kind 4", recomp_live_transport_voice_send(ina_b, frame,
            sizeof frame) && (size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u)) ==
            (int)(GUEST_HEADER + sizeof frame) && packet[4] == 4u &&
            memcmp(packet + GUEST_HEADER, frame, sizeof frame) == 0);
        check("a HELLO-sized frame is refused", !recomp_live_transport_voice_send(ina_b, hello, sizeof hello));
        rollback_hidden = true;
        check("a hidden rollback frame sends no voice", !recomp_live_transport_voice_send(ina_b, frame, sizeof frame));
        rollback_hidden = false;

        /* The game's voice gives way to Opus both ways; its other datagrams do not. */
        check("the game's voice to an Opus peer is taken but not sent", recomp_live_transport_guest_send(ina_b,
            port_1000, game_voice, sizeof game_voice) == (int)sizeof game_voice &&
            read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        check("other game datagrams still go out", recomp_live_transport_guest_send(ina_b, port_1000, game_other,
            sizeof game_other) == (int)sizeof game_other &&
            read_socket(peer_socket, packet, sizeof packet, &source, 1000u) > 0 && packet[GUEST_HEADER + 2u] == 3u);
        size = (int)guest_wire(packet, ina_b, port_1000, game_voice, sizeof game_voice);
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
        check("the game's voice from an Opus peer is dropped", guest_read(data, sizeof data, &from_ina, &from_port) < 0);

        /* Voice off again restores the game's voice to the same peer. */
        recomp_live_transport_set_voice_opus(false);
        check("voice off: no Opus peer", !recomp_live_transport_peer_opus(ina_b));
        size = (int)guest_wire(packet, ina_b, port_1000, game_voice, sizeof game_voice);
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
        check("voice off: the game's voice is heard again", guest_read(data, sizeof data, &from_ina, &from_port) ==
            (int)sizeof game_voice && data[2] == 7u);
    }

    /* A lockstep batch (type 9) goes out a second time: before the next
       lockstep datagram, or at the first pump 8 ms after it. The lockstep's
       start and every other type go out once. */
    {
        uint8_t batch[0xfu + 20u] = {0x20u, 0x00u, 9u};
        uint8_t longer[0xfu + 40u] = {0x34u, 0x00u, 9u};
        uint8_t start[0xfu + 20u] = {0x20u, 0x00u, 9u};
        const uint8_t other[4] = {0x01u, 0x00u, 3u, 0x00u};
        batch[3u + 8u] = 7u;
        longer[3u + 8u] = 8u;
        memset(start + 3u + 8u, 0xff, 4u);
        while (read_socket(peer_socket, packet, sizeof packet, &source, 50u) > 0) {
        }
        uint64_t before = netplay_now_ms();
        check("a lockstep batch goes out", recomp_live_transport_guest_send(ina_b, port_1000, batch, sizeof batch) ==
            (int)sizeof batch && reads_datagram(peer_socket, batch, sizeof batch));
        recomp_live_transport_pump(before);
        check("and not again in the frame that sent it",
            read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        recomp_live_transport_pump(netplay_now_ms() + 100u);
        check("the next frame's pump sends it again", reads_datagram(peer_socket, batch, sizeof batch));
        recomp_live_transport_pump(netplay_now_ms() + 200u);
        check("and only once", read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

        before = netplay_now_ms();
        recomp_live_transport_guest_send(ina_b, port_1000, batch, sizeof batch);
        recomp_live_transport_pump(before);
        recomp_live_transport_guest_send(ina_b, port_1000, longer, sizeof longer);
        check("a batch no pump repeated goes out again before the next", reads_datagram(peer_socket, batch,
            sizeof batch) && reads_datagram(peer_socket, batch, sizeof batch) &&
            reads_datagram(peer_socket, longer, sizeof longer));
        recomp_live_transport_pump(netplay_now_ms() + 100u);
        check("and the next is repeated in turn", reads_datagram(peer_socket, longer, sizeof longer) &&
            read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);

        before = netplay_now_ms();
        recomp_live_transport_guest_send(ina_b, port_1000, batch, sizeof batch);
        recomp_live_transport_pump(before);
        recomp_live_transport_guest_send(ina_b, port_1000, start, sizeof start);
        check("a batch goes out again before the lockstep's start, which goes out once", reads_datagram(peer_socket,
            batch, sizeof batch) && reads_datagram(peer_socket, batch, sizeof batch) &&
            reads_datagram(peer_socket, start, sizeof start));
        check("as does another type", recomp_live_transport_guest_send(ina_b, port_1000, other, sizeof other) ==
            (int)sizeof other && reads_datagram(peer_socket, other, sizeof other));
        recomp_live_transport_pump(netplay_now_ms() + 100u);
        check("and neither is repeated", read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
    }

    /* An address never paired (a search result) is probed through the
       matchmaker, which forwards each probe to the host and its answer back
       with the other's virtual address, never an endpoint. */
    {
        uint32_t qos_ina = ina_f;
        RecompLiveQosEntry qos;
        bool qos_done = false;
        const uint64_t search_t0 = netplay_now_ms() + 100u;
        check("search qos starts", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        for (unsigned i = 0u; i < 5u; ++i) {
            recomp_live_transport_pump(search_t0 + (uint64_t)i * 100u);
            size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
            check("a search probe goes to the matchmaker", size == (int)MATCH_ASKED + 9 &&
                packet[5] == MATCH_SEARCH_QOS && memcmp(packet + 6u, nonce, 8u) == 0 &&
                memcmp(packet + MATCH_ASKED, &ina_f, 4u) == 0 && packet[MATCH_ASKED + 7u] == i &&
                packet[MATCH_ASKED + 8u] == 0u);
            if (size <= 0) break;
            uint8_t answer[5];
            memcpy(answer, packet + MATCH_ASKED + 4u, sizeof answer);
            answer[4] |= 1u;
            size = (int)match_search_qos(packet, nonce, ina_f, answer);
            send_socket(server_socket, &client_endpoint, packet, (size_t)size);
            recomp_live_transport_pump(search_t0 + (uint64_t)i * 100u + 50u);
        }
        check("search qos measures the matchmaker's path", recomp_live_transport_qos_results(0u, &qos, 1u,
            &qos_done) == 1u && qos.state == RECOMP_LIVE_QOS_ANSWERED && qos_done && qos.probes_sent == 5u &&
            qos.probes_received == 5u && qos.rtt_med_ms == 50u);
        recomp_live_transport_qos_stop(0u);

        /* A host that never answers (an older runner) keeps the shipped figure. */
        check("unanswered search qos starts", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        for (unsigned i = 0u; i < 5u; ++i) {
            recomp_live_transport_pump(search_t0 + 1000u + (uint64_t)i * 100u);
            (void)read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
        }
        recomp_live_transport_pump(search_t0 + 1650u);
        check("an unanswered search falls back to 50 ms", recomp_live_transport_qos_results(0u, &qos, 1u,
            &qos_done) == 1u && qos.state == RECOMP_LIVE_QOS_FALLBACK && qos_done && qos.rtt_med_ms == 50u);
        recomp_live_transport_qos_stop(0u);

        /* A searcher's probe, forwarded to this runner as a host, is answered
           through the matchmaker too. */
        const uint8_t probe[5] = {7u, 0u, 2u, 1u, 0u};
        size = (int)match_search_qos(packet, nonce, ina_f, probe);
        send_socket(server_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
        const uint8_t reply[5] = {7u, 0u, 2u, 1u, 1u};
        check("a host answers a search probe through the matchmaker", size == (int)MATCH_ASKED + 9 &&
            packet[5] == MATCH_SEARCH_QOS && memcmp(packet + MATCH_ASKED, &ina_f, 4u) == 0 &&
            memcmp(packet + MATCH_ASKED + 4u, reply, sizeof reply) == 0);
    }

    /* A peer that never answers the probes (an older runner) keeps the
       shipped figure, and no probe reaches the game as a datagram. */
    {
        uint32_t qos_ina = ina_b;
        RecompLiveQosEntry qos;
        bool qos_done = false;
        check("qos fallback starts", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        for (unsigned i = 0u; i < 5u; ++i) {
            recomp_live_transport_pump(qos_t0 + (uint64_t)i * 100u);
            (void)read_socket(peer_socket, packet, sizeof packet, &source, 1000u); /* the probe, unanswered */
        }
        check("an unanswered probe leaves the entry pending", recomp_live_transport_qos_results(0u, &qos, 1u,
            &qos_done) == 1u && qos.state == RECOMP_LIVE_QOS_PENDING && !qos_done);
        recomp_live_transport_pump(qos_t0 + 650u);
        check("an old runner falls back to 50 ms", recomp_live_transport_qos_results(0u, &qos, 1u, &qos_done) ==
            1u && qos.state == RECOMP_LIVE_QOS_FALLBACK && qos_done && qos.rtt_med_ms == 50u &&
            qos.probes_sent == 5u && qos.probes_received == 0u);
        check("no probe reaches the game", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
        recomp_live_transport_qos_stop(0u);
    }

    /* A punch with the other token must not move a path that already works. */
    size = (int)punch_wire(packet, ina_b, port_1000, SOCKET_NONCE);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms() + 2100u);
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"stolen", 6u);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    check("a wrong token's path is not the peer's", guest_read(data, sizeof data, &from_ina, &from_port) < 0);

    /* A datagram from a source that is not that path is not the peer's. */
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"forged", 6u);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    check("a forged datagram is dropped", guest_read(data, sizeof data, &from_ina, &from_port) < 0);

    /* An address nobody introduced never claims a slot. */
    size = (int)guest_wire(packet, ina_f, port_1000, (const uint8_t *)"stranger", 8u);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    check("a datagram for an unknown address is dropped",
        guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    check("and does not claim the peer", recomp_live_transport_guest_send(ina_f, port_1000,
        (const uint8_t *)"ask", 3u) == 3 && connects == 2u && connected_ina == ina_f);

    /* --- game datagrams both ways --- */
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"hello", 5u);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("a datagram from the peer arrives", guest_read(data, sizeof data, &from_ina, &from_port) == 5 &&
        memcmp(data, "hello", 5u) == 0 && from_ina == ina_b && from_port == port_1000);
    check("this side sends to the peer", recomp_live_transport_guest_send(ina_b, port_1000,
        (const uint8_t *)"world", 5u) == 5);
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("the peer receives it", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload,
        &payload_size) && from_ina == ina_a && memcmp(payload, "world", 5u) == 0);
    check("the peer port crosses", from_port == port_1000);

    /* A type-9 datagram is the game's own lockstep, which only a session drops. */
    const uint8_t lockstep[4] = {0u, 0u, 9u, 0u};
    size = (int)guest_wire(packet, ina_b, port_1000, lockstep, sizeof lockstep);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("outside a session a type-9 datagram arrives", guest_read(data, sizeof data, &from_ina, &from_port) == 4 &&
        data[2] == 9u);

    /* --- a session: the receive log, a rewind and the type-9 drop --- */
    rollback_active = true;
    rollback_hidden = false;
    rollback_frame = 0u;
    recomp_live_transport_session_begin();
    for (unsigned i = 0u; i < 2u; ++i) {
        const uint8_t body[2] = {(uint8_t)('r'), (uint8_t)('0' + i)};
        size = (int)guest_wire(packet, ina_b, port_1000, body, sizeof body);
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    }
    check("frame 0 receives both", guest_read(data, sizeof data, &from_ina, &from_port) == 2 && data[1] == '0' &&
        guest_read(data, sizeof data, &from_ina, &from_port) == 2 && data[1] == '1');
    check("frame 0 has no third", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    rollback_hidden = true;
    check("a rewind replays frame 0 in order", guest_read(data, sizeof data, &from_ina, &from_port) == 2 &&
        data[1] == '0' && guest_read(data, sizeof data, &from_ina, &from_port) == 2 && data[1] == '1');
    check("and then stops", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    rollback_hidden = false;
    rollback_frame = 1u;
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"n1", 2u);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("frame 1 receives its datagram", guest_read(data, sizeof data, &from_ina, &from_port) == 2 &&
        memcmp(data, "n1", 2u) == 0);
    rollback_hidden = true;
    check("a rewind replays frame 1", guest_read(data, sizeof data, &from_ina, &from_port) == 2 &&
        memcmp(data, "n1", 2u) == 0 && guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    /* A second rewind to frame 1, after only shown frames, replays it again. */
    rollback_hidden = false;
    rollback_frame = 2u;
    recomp_live_transport_frame_begin();
    check("frame 2 has nothing", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    rollback_hidden = true;
    rollback_frame = 1u;
    recomp_live_transport_frame_begin();
    check("a second rewind replays frame 1 again", guest_read(data, sizeof data, &from_ina, &from_port) == 2 &&
        memcmp(data, "n1", 2u) == 0);
    rollback_hidden = false;
    rollback_frame = 2u;
    size = (int)guest_wire(packet, ina_b, port_1000, lockstep, sizeof lockstep);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("in a session a type-9 datagram is dropped", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    rollback_hidden = true;
    check("and was not logged", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    /* Voice datagrams (type 7) cross on live frames but stay off the rewind log. */
    rollback_hidden = false;
    rollback_frame = 3u;
    recomp_live_transport_frame_begin();
    uint8_t voice_msg[14];
    memset(voice_msg, 0, sizeof voice_msg);
    voice_msg[0] = 12u;
    voice_msg[2] = 7u;
    voice_msg[3] = 1u;
    size = (int)guest_wire(packet, ina_b, port_1000, voice_msg, sizeof voice_msg);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("in a session a voice datagram arrives live",
        guest_read(data, sizeof data, &from_ina, &from_port) == (int)sizeof voice_msg && data[2] == 7u);
    rollback_hidden = true;
    recomp_live_transport_frame_begin();
    check("and a voice datagram is not replayed on rewind",
        guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    /* A frame run again does not send again, but reports the length. */
    check("a rewind drops the frame's send", recomp_live_transport_guest_send(ina_b, port_1000,
        (const uint8_t *)"again", 5u) == 5);
    recomp_live_transport_pump(netplay_now_ms());
    check("the peer hears nothing from the rewind", read_socket(peer_socket, packet, sizeof packet, &source,
        50u) < 0);
    /* A new session counts from 0 again; the old log must not replay in it. */
    rollback_hidden = false;
    rollback_frame = 0u;
    recomp_live_transport_session_begin();
    rollback_hidden = true;
    check("a new session does not replay the last one", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    rollback_hidden = false;
    /* What the game has not read yet outlives the session: after a KO its own
       lockstep reads what the other side sent. */
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"ended", 5u);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    recomp_live_transport_session_end();
    rollback_active = false;
    check("a session end keeps what the game has not read", guest_read(data, sizeof data, &from_ina, &from_port) == 5 &&
        memcmp(data, "ended", 5u) == 0);

    /* --- the relay: introduced relayed, a relayed packet, and the fallback --- */
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_c;
    intro.relay = true;
    recomp_live_transport_peer(&intro);
    check("a relayed introduction is reachable", reachable(ina_c));
    const size_t relayed = guest_wire(packet, ina_c, port_1000, (const uint8_t *)"relayed", 7u);
    size = (int)match_relay(packet + 512, nonce, packet, relayed);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    check("a relayed datagram arrives", guest_read(data, sizeof data, &from_ina, &from_port) == 7 &&
        memcmp(data, "relayed", 7u) == 0 && from_ina == ina_c);
    check("this side relays back", recomp_live_transport_guest_send(ina_c, port_1000, (const uint8_t *)"back", 4u)
        == 4);
    size = read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
    uint32_t destination = 0u;
    check("the relay names its addressee", size > (int)MATCH_ASKED && parse_live_relay(packet, (size_t)size,
        &destination, &from_ina, &from_port, &payload, &payload_size) && destination == ina_c &&
        from_ina == ina_a && memcmp(payload, "back", 4u) == 0);
    check("the relay state follows the route", recomp_live_transport_relay(ina_c) &&
        !recomp_live_transport_relay(ina_b));

    /* QoS probes ride the relay too, so a relayed fight's figure is the
       relay's round trip rather than the shipped constant. */
    {
        uint32_t qos_inas[1] = {ina_c};
        RecompLiveQosEntry qos;
        bool qos_done = false;
        const uint64_t relay_t0 = netplay_now_ms() + 100u;
        check("relayed qos starts", recomp_live_transport_qos_start(0u, qos_inas, 1u));
        for (unsigned i = 0u; i < 5u; ++i) {
            recomp_live_transport_pump(relay_t0 + (uint64_t)i * 100u);
            size = read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
            check("a qos probe is relayed", size > (int)MATCH_ASKED && parse_live_relay(packet, (size_t)size,
                &destination, &from_ina, &from_port, &payload, &payload_size) && destination == ina_c &&
                parsed_kind == 3u && payload_size == 5u);
            if (size <= 0 || payload == NULL) break;
            uint8_t answer[5];
            memcpy(answer, payload, sizeof answer);
            answer[4] |= 1u;
            size = (int)guest_wire(packet + 512, ina_c, port_1000, answer, sizeof answer);
            packet[512u + 4u] = 3u;
            size = (int)match_relay(packet, nonce, packet + 512, (size_t)size);
            send_socket(server_socket, &client_endpoint, packet, (size_t)size);
            recomp_live_transport_pump(relay_t0 + (uint64_t)i * 100u + 50u);
        }
        check("relayed qos measures the relay", recomp_live_transport_qos_results(0u, &qos, 1u, &qos_done) ==
            1u && qos.state == RECOMP_LIVE_QOS_ANSWERED && qos_done && qos.rtt_med_ms == 50u);
        recomp_live_transport_qos_stop(0u);
    }

    /* A rollback packet of 1,185 bytes is the largest the relay has to carry. */
    for (unsigned i = 0u; i < 1185u; ++i) data[i] = (uint8_t)(i * 7u);
    check("a full rollback packet is taken", recomp_live_transport_guest_send(ina_c, port_1000, data, 1185u) == 1185);
    size = read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
    check("a 1,185-byte datagram is relayed", size == (int)(MATCH_ASKED + 4u + GUEST_HEADER + 1185u) &&
        parse_live_relay(packet, (size_t)size, &destination, &from_ina, &from_port, &payload, &payload_size) &&
        destination == ina_c && payload_size == 1185u && memcmp(payload, data, 1185u) == 0);
    check("one byte over is refused on the relay", recomp_live_transport_guest_send(ina_c, port_1000, data, 1186u) ==
        -2);
    check("and nothing reaches the relay", read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);

    /* No answer for 1.5 s: the packets go through the matchmaker, as a room's do. */
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_d;
    intro.public_endpoint = recomp_net_addr_from_ipv4(htonl(INADDR_LOOPBACK), htons(9u)); /* nothing listens there */
    memcpy(intro.token, RELAY_TOKEN, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    recomp_live_transport_pump(netplay_now_ms() + 1000u);
    check("still punching at 1 s", !recomp_live_transport_relay(ina_d));
    recomp_live_transport_pump(netplay_now_ms() + 2000u);
    check("the fallback relays after 1.5 s", reachable(ina_d));
    check("and says so", recomp_live_transport_relay(ina_d));
    size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u);
    check("and tells the other side with a relayed punch", size > (int)MATCH_ASKED &&
        parse_live_relay(packet, (size_t)size, &destination, &from_ina, &from_port, &payload, &payload_size) &&
        destination == ina_d && payload_size == 8u && parsed_kind == 2u && memcmp(payload, RELAY_TOKEN, 8u) == 0);
    check("and sends there", recomp_live_transport_guest_send(ina_d, port_1000, (const uint8_t *)"late", 4u) == 4);
    size = read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
    check("the fallback's packet is relayed", size > (int)MATCH_ASKED && parse_live_relay(packet, (size_t)size,
        &destination, &from_ina, &from_port, &payload, &payload_size) && destination == ina_d &&
        memcmp(payload, "late", 4u) == 0);

    /* A direct path that opens late: the first punches go unanswered, so the
       peer falls back to the relay, then the relayed peer's slow background
       punch reaches the endpoint, and a checked answer moves the path back. */
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_h;
    intro.public_endpoint = recomp_net_addr_from_ipv4(upgrade_address.sin_addr.s_addr, upgrade_address.sin_port);
    memcpy(intro.token, UPGRADE_TOKEN, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    recomp_live_transport_pump(netplay_now_ms() + 2000u);
    check("a silent endpoint falls back to the relay", recomp_live_transport_relay(ina_h));
    (void)read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u); /* the relayed punch */
    recomp_live_transport_pump(netplay_now_ms() + 4500u);
    size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
    check("a background punch reaches the endpoint", size > 0 && parse_guest(packet, (size_t)size, &from_ina,
        &from_port, &payload, &payload_size) && from_ina == ina_a && parsed_kind == 2u && payload_size == 8u &&
        memcmp(payload, UPGRADE_TOKEN, 8u) == 0);
    /* A relayed peer ignores a direct punch with its token from an unintroduced
       endpoint, and only upgrades when an introduced endpoint answers. */
    size = (int)punch_wire(packet, ina_h, port_1000, UPGRADE_TOKEN);
    packet[size++] = 1u;
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("an unintroduced endpoint cannot upgrade a relayed peer", recomp_live_transport_relay(ina_h));
    size = (int)punch_wire(packet, ina_h, port_1000, UPGRADE_TOKEN);
    packet[size++] = 1u; /* an answer carries a ninth byte of 1 */
    send_socket(upgrade_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("a checked answer moves the peer back to direct", reachable(ina_h) &&
        !recomp_live_transport_relay(ina_h));
    while (read_socket(server_socket, packet, sizeof packet, &client_endpoint, 50u) > 0) {
    }
    check("the game's datagram goes straight to the endpoint", recomp_live_transport_guest_send(ina_h, port_1000,
        (const uint8_t *)"direct", 6u) == 6);
    size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
    check("and arrives there", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload,
        &payload_size) && from_ina == ina_a && parsed_kind == 1u && payload_size == 6u &&
        memcmp(payload, "direct", 6u) == 0);
    check("not through the server", read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);
    size = (int)guest_wire(packet, ina_h, port_1000, (const uint8_t *)"late", 4u);
    size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    check("a relayed datagram in flight still reaches the game", guest_read(data, sizeof data, &from_ina,
        &from_port) == 4 && memcmp(data, "late", 4u) == 0 && from_ina == ina_h);
    check("and does not turn the relay back on", !recomp_live_transport_relay(ina_h));

    /* Once the direct path (even after a NAT rebind away from the introduced
       endpoint) goes quiet past the grace window, a relayed packet switches
       this side back to the relay, and the previously authenticated direct
       endpoint can still recover P2P. */
    size = (int)punch_wire(packet, ina_h, port_1000, UPGRADE_TOKEN);
    packet[size++] = 1u;
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    nap_ms(550u);
    size = (int)guest_wire(packet, ina_h, port_1000, (const uint8_t *)"back", 4u);
    size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    check("a stale direct path falls back when the peer relays", guest_read(data, sizeof data, &from_ina,
        &from_port) == 4 && memcmp(data, "back", 4u) == 0 && from_ina == ina_h &&
        recomp_live_transport_relay(ina_h));
    (void)read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u); /* relayed punch */

    /* The previously authenticated NAT-rebound endpoint can still recover P2P
       from relay; entering --relay-only closes that direct receive path, and
       leaving --relay-only reopens the direct-upgrade punch window. */
    size = (int)punch_wire(packet, ina_h, port_1000, UPGRADE_TOKEN);
    packet[size++] = 1u;
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("a previously authenticated NAT endpoint recovers P2P from relay", !recomp_live_transport_relay(ina_h));
    intro.relay = true;
    recomp_live_transport_peer(&intro);
    check("entering --relay-only turns relay on", recomp_live_transport_relay(ina_h));
    (void)read_socket(server_socket, packet, sizeof packet, &client_endpoint, 1000u); /* relayed punch */
    size = (int)guest_wire(packet, ina_h, port_1000, (const uint8_t *)"drop", 4u);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("entering --relay-only drops old direct packets", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    while (read_socket(upgrade_socket, packet, sizeof packet, &source, 50u) > 0) {
    }
    intro.relay = false;
    recomp_live_transport_peer(&intro);
    recomp_live_transport_pump(netplay_now_ms() + 100u);
    size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
    check("leaving --relay-only reopens direct-upgrade punching", size > 0 && parse_guest(packet, (size_t)size,
        &from_ina, &from_port, &payload, &payload_size) && from_ina == ina_a && parsed_kind == 2u &&
        payload_size == 8u && memcmp(payload, UPGRADE_TOKEN, 8u) == 0);

    /* A relay-only peer stays on the relay even when a direct punch with its token arrives. */
    const uint8_t no_token[8] = {0};
    size = (int)punch_wire(packet, ina_c, port_1000, no_token);
    packet[size++] = 1u;
    send_socket(upgrade_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("a relay-only peer stays on the relay", recomp_live_transport_relay(ina_c));

    /* The other side switched to the relay with a token this side never got:
       its relayed punch turns the relay on but never reaches the game. */
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_g;
    intro.public_endpoint = recomp_net_addr_from_ipv4(htonl(INADDR_LOOPBACK), htons(9u));
    memcpy(intro.token, RELAY_TOKEN, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    size = (int)punch_wire(packet, ina_g, port_1000, (const uint8_t *)"NEWTOKEN");
    size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("an unknown relayed punch turns the relay on", recomp_live_transport_relay(ina_g));
    check("and the game never reads it", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    (void)read_socket(server_socket, packet, sizeof packet, &client_endpoint, 100u); /* this side's relayed punch */
    /* Nor does one that arrives once the relay is on. */
    size = (int)punch_wire(packet, ina_c, port_1000, (const uint8_t *)"OLDTOKEN");
    size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    check("a relayed punch while relaying never reaches the game",
        guest_read(data, sizeof data, &from_ina, &from_port) < 0);

    /* The game sent to g and g answered: a quiet peer that owes nothing is
       never asked for again. */
    check("send to the re-paired player", recomp_live_transport_guest_send(ina_g, port_1000, (const uint8_t *)"q", 1u)
        == 1);
    (void)read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
    size = (int)guest_wire(packet, ina_g, port_1000, (const uint8_t *)"a", 1u);
    size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
    send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
    check("the re-paired player answers", guest_read(data, sizeof data, &from_ina, &from_port) == 1);

    /* The game keeps sending to a player that never answers: after 10 s the
       transport asks the matchmaker for it again, once until the next send. */
    /* 11 s on, only the peers left with unanswered sends are asked for. */
    const unsigned connects_before = connects;
    recomp_live_transport_pump(netplay_now_ms() + 11000u);
    const unsigned asked = connects - connects_before;
    bool asked_g = false;
    for (unsigned i = connects_before; i < connects; ++i) asked_g = asked_g || connect_log[i % 16u] == ina_g;
    check("a silent player is asked for again", asked != 0u && connected_ina == ina_d);
    check("one that answered is not", !asked_g);
    recomp_live_transport_pump(netplay_now_ms() + 12000u);
    check("but not again without a new send", connects == connects_before + asked);

    /* A pairing without endpoints relays at once. */
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_e;
    recomp_live_transport_peer(&intro);
    recomp_live_transport_pump(netplay_now_ms());
    check("no endpoints relays at once", reachable(ina_e));
    check("and sends there", recomp_live_transport_guest_send(ina_e, port_1000, (const uint8_t *)"none", 4u) == 4);
    size = read_relayed(server_socket, packet, sizeof packet, &client_endpoint);
    check("the pairing's packet is relayed", size > (int)MATCH_ASKED && parse_live_relay(packet, (size_t)size,
        &destination, &from_ina, &from_port, &payload, &payload_size) && destination == ina_e &&
        memcmp(payload, "none", 4u) == 0);

    /* --- a bound rollback session over the same route --- */
    static RecompNetplay net;
    static RecompNetplay peer_net;
    static RecompRollbackSession session, peer_session;
    recomp_rollback_init(&session, 0u);
    recomp_rollback_init(&peer_session, 0u);
    memset(&net, 0, sizeof net);
    memset(&peer_net, 0, sizeof peer_net);
    RecompInputGamepad pad;
    memset(&pad, 0, sizeof pad);
    pad.buttons = 7u;
    pad.analog_buttons[3] = 0xffu;
    recomp_rollback_add_local(&session, &pad);
    check("bind the rollback session", recomp_live_transport_bind_rollback(ina_b, &net));
    check("the bound session names its opponent", recomp_net_addr_ipv4(&net.peer) == ina_b && net.peer.port == port_1000);
    recomp_netplay_send(&net, &session, 0);
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("the session's packet crosses as a guest datagram", size > 0 && parse_guest(packet, (size_t)size,
        &from_ina, &from_port, &payload, &payload_size) && from_ina == ina_a && payload_size >= 4u &&
        memcmp(payload, "D2R2", 4u) == 0 &&
        recomp_netplay_decode(&peer_net, &peer_session, payload, payload_size) && peer_session.remote_count == 1u &&
        peer_session.remote[0].buttons == 7u && peer_session.remote[0].analog_buttons[3] == 0xffu);
    memset(&pad, 0, sizeof pad);
    pad.buttons = 9u;
    recomp_rollback_add_local(&peer_session, &pad);
    const size_t peer_packet = recomp_netplay_encode(&peer_net, &peer_session, 0, data);
    size = (int)guest_wire(packet, ina_b, port_1000, data, peer_packet);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_netplay_receive(&net, &session);
    check("the session receives the peer's pads", session.remote_count == 1u && session.remote[0].buttons == 9u);
    const uint8_t goodbye[4] = {'D', '2', 'B', 'Y'};
    /* A goodbye from a source that is not the path is not the peer's, even when
       it names the bound opponent. */
    size = (int)guest_wire(packet, ina_b, port_1000, goodbye, sizeof goodbye);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    recomp_netplay_receive(&net, &session);
    check("a forged goodbye is dropped", !net.peer_left);
    size = (int)guest_wire(packet, ina_b, port_1000, goodbye, sizeof goodbye);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_netplay_receive(&net, &session);
    check("the peer's goodbye crosses the route", net.peer_left);
    /* One still in the socket when the next session begins belongs to the last. */
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    spin_ms(20u);
    recomp_live_transport_session_begin();
    net.peer_left = false;
    recomp_netplay_receive(&net, &session);
    check("a new session drops the last one's goodbye still in the socket", !net.peer_left);
    /* A failed session's goodbye takes the same route, and never reaches the game. */
    const uint8_t ended[5] = {'D', '2', 'E', 'N', 4u};
    size = (int)guest_wire(packet, ina_b, port_1000, ended, sizeof ended);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_netplay_receive(&net, &session);
    check("a failed session's goodbye crosses the route", net.peer_ended && !net.peer_left);
    check("its reason byte crosses with it", net.peer_end_reason == 4u);
    check("a failed session's goodbye is not the game's", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    net.peer_ended = false;
    net.peer_end_reason = 0u;
    /* This side's leave crosses more than once, so one lost datagram does not
       leave the other player waiting for the 15 s timeout. */
    recomp_netplay_send_goodbye(&net, true, 0u);
    unsigned goodbyes = 0u;
    for (;;) {
        size = read_socket(peer_socket, packet, sizeof packet, &source, 50u);
        if (size <= 0) break;
        uint32_t goodbye_ina = 0u;
        uint16_t goodbye_port = 0u;
        const uint8_t *body = NULL;
        size_t body_size = 0u;
        if (parse_guest(packet, (size_t)size, &goodbye_ina, &goodbye_port, &body, &body_size) &&
            body_size == sizeof goodbye && memcmp(body, goodbye, sizeof goodbye) == 0)
            ++goodbyes;
    }
    check("a leave crosses more than once", goodbyes >= 3u);
    /* A rollback packet pumped into the queue is readable with nothing left on the socket. */
    check("nothing pending is not readable", !recomp_live_transport_wait_readable(0u));
    size = (int)guest_wire(packet, ina_b, port_1000, goodbye, sizeof goodbye);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("a queued rollback packet is readable at once", recomp_live_transport_wait_readable(0u));
    recomp_netplay_receive(&net, &session);
    check("once read, nothing is readable", !recomp_live_transport_wait_readable(0u));
    recomp_live_transport_unbind_rollback();
    /* A goodbye that arrives after this side's session ended belongs to no session and
       must not reach the game's recvfrom as one of its own datagrams. */
    size = (int)guest_wire(packet, ina_b, port_1000, goodbye, sizeof goodbye);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    check("a late goodbye is not handed to the game", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    check("no session without an opponent", !recomp_live_transport_bind_rollback(ina_b, NULL));
    check("no session without a net", !recomp_live_transport_bind_rollback(0u, &net));

    /* A session that ended under the game queues the game's own type-6 player-left
       datagram from the opponent, so the fight's pages leave instead of waiting on a
       lockstep that will never come. */
    const uint64_t peer_xuid = 0x0009123456789abcull;
    recomp_live_transport_session_player_left(ina_b, peer_xuid);
    check("client leave is the game's type 6 with opponent XUID",
        guest_read(data, sizeof data, &from_ina, &from_port) == 11 &&
        recomp_live_game_datagram_ok(data, 11u) && data[0] == 9u && data[1] == 0u && data[2] == 6u &&
        memcmp(data + 3u, &peer_xuid, sizeof peer_xuid) == 0 && from_ina == ina_b && from_port == port_1000);
    recomp_live_transport_session_player_left(ina_b, 0u);
    recomp_live_transport_session_player_left(0u, peer_xuid);
    check("invalid type-6 leave queues nothing", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    /* Forwarding a client's drop to a live third-party host sends the same
       type-6 datagram over the network instead of queueing it locally. */
    recomp_live_transport_notify_host_player_left(ina_b, peer_xuid);
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("notify host sends type 6 with dropped XUID over the wire",
        size == 11 + 11 && memcmp(packet, "D2GD", 4u) == 0 && packet[4] == 1u &&
        recomp_live_game_datagram_ok(packet + 11u, 11u) && packet[11] == 9u && packet[12] == 0u &&
        packet[13] == 6u && memcmp(packet + 14u, &peer_xuid, sizeof peer_xuid) == 0);
    recomp_live_transport_notify_host_player_left(ina_b, 0u);
    recomp_live_transport_notify_host_player_left(0u, peer_xuid);
    check("invalid notify host sends nothing",
        read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
    /* A fight's packets have the link to themselves: a QoS lookup started
       while the rollback session is bound settles at the shipped figure
       without sending a probe. */
    {
        uint32_t qos_ina = ina_b;
        RecompLiveQosEntry qos;
        bool qos_done = false;
        check("bind for the qos check", recomp_live_transport_bind_rollback(ina_b, &net));
        check("qos starts in a fight", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        recomp_live_transport_pump(netplay_now_ms() + 100u);
        check("a fight sends no qos probe", read_socket(peer_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        check("and settles at 50 ms", recomp_live_transport_qos_results(0u, &qos, 1u, &qos_done) == 1u &&
            qos.state == RECOMP_LIVE_QOS_FALLBACK && qos_done && qos.probes_sent == 0u && qos.rtt_med_ms == 50u);
        recomp_live_transport_qos_stop(0u);
        const uint8_t probe[5] = {9u, 0u, 0u, 0u, 0u};
        size = (int)match_search_qos(packet, nonce, ina_f, probe);
        send_socket(server_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a fight answers no search probe", read_socket(server_socket, packet, sizeof packet, &source,
            QUIET_MS) < 0);
        recomp_live_transport_unbind_rollback();
    }

    /* --- the guest's winsock and XNet thunks --- */
    check("closesocket", call(recomp_live_transport_lookup(0x00381024u), args, 1u) == 0u);
    check("ioctlsocket", call(recomp_live_transport_lookup(0x0038103au), args, 3u) == 0u);
    check("shutdown", call(recomp_live_transport_lookup(0x0038102fu), args, 2u) == 0u);
    check("no such API", recomp_live_transport_lookup(0x00dead00u) == NULL);

    uint8_t *to = recomp_memory(TO_ADDR, 16u);
    memset(to, 0, 16u);
    to[0] = 2u;
    memcpy(to + 2u, &port_1000, 2u);
    memcpy(to + 4u, &ina_b, 4u);
    memcpy(recomp_memory(DATA, 5u), "thunk", 5u);
    args[0] = 0x100u; args[1] = DATA; args[2] = 5u; args[3] = 0u; args[4] = TO_ADDR; args[5] = 16u;
    check("sendto reports the length", call(recomp_live_transport_lookup(0x003810c0u), args, 6u) == 5u);
    size = read_socket(peer_socket, packet, sizeof packet, &source, 1000u);
    check("sendto reaches the peer", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload,
        &payload_size) && memcmp(payload, "thunk", 5u) == 0);

    /* recvfrom skips what the game's handlers would read past their buffers:
       not a game datagram, then a type 15 naming handler 12 of 12. */
    size = (int)guest_wire(packet, ina_b, port_1000, (const uint8_t *)"not", 3u);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    {
        uint8_t hostile[0x15 + 0x14];
        memset(hostile, 0, sizeof hostile);
        hostile[2] = 15u;
        hostile[3] = 12u;
        hostile[0x13] = 0x14u;
        size = (int)guest_wire(packet, ina_b, port_1000, hostile, sizeof hostile);
        send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    }
    const uint8_t via[3] = {1u, 0u, 5u}; /* type 5, as online_send_keepalives (0x2a2c00) sends it */
    size = (int)guest_wire(packet, ina_b, port_1000, via, sizeof via);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    memset(recomp_memory(DATA, 8u), 0, 8u);
    memset(recomp_memory(FROM, 16u), 0xff, 16u);
    *recomp_memory_u32(FROM_LENGTH) = 0u;
    args[0] = 0x100u; args[1] = DATA; args[2] = 8u; args[3] = 0u; args[4] = FROM; args[5] = FROM_LENGTH;
    check("recvfrom returns the datagram", call(recomp_live_transport_lookup(0x003810a2u), args, 6u) == 3u);
    const uint8_t *guest_from = recomp_memory(FROM, 16u);
    check("recvfrom names the sender", guest_from[0] == 2u && memcmp(guest_from + 2u, &port_1000, 2u) == 0 &&
        memcmp(guest_from + 4u, &ina_b, 4u) == 0 && *recomp_memory_u32(FROM_LENGTH) == 16u);
    check("recvfrom copies the payload", memcmp(recomp_memory(DATA, 3u), via, 3u) == 0);
    args[0] = 0x100u; args[1] = DATA; args[2] = 8u; args[3] = 0u; args[4] = 0u; args[5] = 0u;
    check("an empty recvfrom would block", call(recomp_live_transport_lookup(0x003810a2u), args, 6u) == 0xffffffffu);
    check("and says WSAEWOULDBLOCK", call(recomp_live_transport_lookup(0x003814d3u), args, 0u) == 10035u);

    uint8_t *xnaddr = recomp_memory(XNADDR, 0x24u);
    memset(xnaddr, 0, 0x24u);
    memcpy(xnaddr, &ina_b, 4u);
    memset(recomp_memory(INADDR_OUT, 4u), 0, 4u);
    args[0] = XNADDR; args[1] = KID_OUT; args[2] = INADDR_OUT;
    check("XNetXnAddrToInAddr", call(recomp_live_transport_lookup(0x00380f9fu), args, 3u) == 0u &&
        memcmp(recomp_memory(INADDR_OUT, 4u), &ina_b, 4u) == 0);
    memset(recomp_memory(XNADDR_OUT, 0x24u), 0, 0x24u);
    args[0] = ina_b; args[1] = XNADDR_OUT; args[2] = KID_OUT;
    check("XNetInAddrToXnAddr", call(recomp_live_transport_lookup(0x00381109u), args, 3u) == 0u);
    {
        const uint8_t *filled = recomp_memory(XNADDR_OUT, 0x24u);
        check("the XNADDR names the address twice", memcmp(filled, &ina_b, 4u) == 0 &&
            memcmp(filled + 4u, &ina_b, 4u) == 0);
        check("and an Xbox NIC address", filled[10] == 0x00u && filled[11] == 0x50u && filled[12] == 0xf2u);
    }
    /* A new LPEER with another pair token or endpoint forgets the dead route. */
    uint8_t fresh_token[8];
    memcpy(fresh_token, PAIR_TOKEN, sizeof fresh_token);
    fresh_token[0] ^= 0xffu;
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = ina_b;
    intro.public_endpoint = recomp_net_addr_from_ipv4(htonl(INADDR_LOOPBACK), htons(9u));
    memcpy(intro.token, fresh_token, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    check("a moved introduction drops the old route", !reachable(ina_b));
    size = (int)punch_wire(packet, ina_b, port_1000, fresh_token);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms() + 100u);
    check("the new token connects from any source", reachable(ina_b));

    /* The peer's HELLO can come before this side's first HELLO is due: it is
       answered at once, and its stale frames never reach the voice engine. */
    {
        const uint8_t hello[3] = {1u, 0u, 0u};
        const uint8_t hello_reply[3] = {1u, 0u, 1u};
        uint8_t voice[64];
        uint32_t voice_ina = 0u;
        const uint8_t old_frame[7] = {1u, 0u, 1u, 'o', 'l', 'd', '!'};
        const uint8_t new_frame[7] = {1u, 0u, 2u, 'n', 'e', 'w', '!'};
        recomp_live_transport_set_voice_opus(true);
        check("the re-introduced peer is not Opus yet", !recomp_live_transport_peer_opus(ina_b));
        while (read_socket(intruder_socket, packet, sizeof packet, &source, QUIET_MS) > 0) {
        }
        /* An answer (sequence 1) makes an Opus peer and is never answered back. */
        size = (int)guest_wire(packet, ina_b, port_1000, hello_reply, sizeof hello_reply);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a HELLO answer makes an Opus peer without a reply", recomp_live_transport_peer_opus(ina_b) &&
            read_socket(intruder_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        /* The peer restarts and forgets us: its HELLO is answered once per 2 s, though we already are Opus. */
        size = (int)guest_wire(packet, ina_b, port_1000, hello, sizeof hello);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a HELLO from an Opus peer is answered with sequence 1", recomp_live_transport_peer_opus(ina_b) &&
            (size = read_socket(intruder_socket, packet, sizeof packet, &source, 1000u)) ==
            (int)(GUEST_HEADER + 3u) && packet[4] == 4u &&
            memcmp(packet + GUEST_HEADER, hello_reply, sizeof hello_reply) == 0);
        check("the answer is sent once", read_socket(intruder_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        size = (int)guest_wire(packet, ina_b, port_1000, hello, sizeof hello);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a second HELLO inside 2 s is rate limited",
            read_socket(intruder_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        spin_ms(2100u);
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a HELLO after 2 s is answered again", read_socket(intruder_socket, packet, sizeof packet, &source,
            1000u) == (int)(GUEST_HEADER + 3u));

        size = (int)guest_wire(packet, ina_b, port_1000, old_frame, sizeof old_frame);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        spin_ms(250u);
        size = (int)guest_wire(packet, ina_b, port_1000, new_frame, sizeof new_frame);
        packet[4] = 4u;
        send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("a frame queued over 200 ms ago is dropped, a fresh one kept", recomp_live_transport_voice_receive(
            &voice_ina, voice, sizeof voice) == (int)sizeof new_frame && memcmp(voice, new_frame, sizeof new_frame) == 0 &&
            recomp_live_transport_voice_receive(&voice_ina, voice, sizeof voice) < 0);
        recomp_live_transport_set_voice_opus(false);
    }

    /* A full table keeps the newest peer: nine introductions evict the stalest. */
    check("bind again for the eviction test", recomp_live_transport_bind_rollback(ina_b, &net));
    uint32_t newest_ina = 0u;
    uint8_t newest_token[8] = {0u};
    for (unsigned i = 0u; i < 9u; ++i) {
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = net_ina(0x0a000010u + i);
        intro.public_endpoint = recomp_net_addr_from_ipv4(peer_address.sin_addr.s_addr, peer_address.sin_port);
        for (unsigned b = 0u; b < sizeof intro.token; ++b) intro.token[b] = (uint8_t)(0x40u + i + b);
        recomp_live_transport_peer(&intro);
        newest_ina = intro.virtual_ina;
        memcpy(newest_token, intro.token, sizeof newest_token);
    }
    check("the bound opponent survives the eviction", reachable(ina_b));
    size = (int)punch_wire(packet, newest_ina, port_1000, newest_token);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms() + 200u);
    check("the newest peer still connects", reachable(newest_ina));
    /* Strangers' introductions cannot push out a peer heard just now. */
    for (unsigned i = 0u; i < 8u; ++i) {
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = net_ina(0x0a000050u + i);
        intro.public_endpoint = recomp_net_addr_from_ipv4(peer_address.sin_addr.s_addr, peer_address.sin_port);
        for (unsigned b = 0u; b < sizeof intro.token; ++b) intro.token[b] = (uint8_t)(0x90u + i + b);
        recomp_live_transport_peer(&intro);
    }
    check("introductions do not evict a peer heard lately", reachable(newest_ina));
    recomp_live_transport_unbind_rollback();

    /* A frame that stalls past the probe window ends the lookup on the replies
       it has: no later probe goes out, and one probe's answer is not a median. */
    {
        uint32_t qos_ina = ina_b;
        RecompLiveQosEntry qos;
        bool qos_done = false;
        const uint64_t window_t0 = netplay_now_ms() + 300u;
        while (read_socket(peer_socket, packet, sizeof packet, &source, 20u) >= 0) {} /* earlier traffic */
        check("qos starts for a stalled frame", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        recomp_live_transport_pump(window_t0);
        (void)read_socket(peer_socket, packet, sizeof packet, &source, 1000u); /* the first probe */
        recomp_live_transport_pump(window_t0 + 700u);
        check("a stalled frame settles the lookup", recomp_live_transport_qos_results(0u, &qos, 1u, &qos_done) ==
            1u && qos.state == RECOMP_LIVE_QOS_FALLBACK && qos_done && qos.probes_sent == 1u);
        size = read_socket(peer_socket, packet, sizeof packet, &source, 50u);
        check("and sends no probe after the window", size < 0 || !parse_guest(packet, (size_t)size, &from_ina,
            &from_port, &payload, &payload_size) || parsed_kind != 3u);
        recomp_live_transport_qos_stop(0u);
    }

    /* A paired peer forgotten after every probe went out is a no-reply entry,
       not the shipped 50 ms. */
    {
        uint32_t qos_ina = ina_b;
        RecompLiveQosEntry qos;
        bool qos_done = false;
        const uint64_t late_t0 = netplay_now_ms() + 300u;
        check("qos starts for a late forget", recomp_live_transport_qos_start(0u, &qos_ina, 1u));
        for (unsigned i = 0u; i < 5u; ++i) {
            recomp_live_transport_pump(late_t0 + (uint64_t)i * 100u);
            (void)read_socket(peer_socket, packet, sizeof packet, &source, 1000u); /* unanswered */
        }
        recomp_live_transport_forget(ina_b);
        recomp_live_transport_pump(late_t0 + 500u);
        check("a peer forgotten after its last probe is a no-reply entry",
            recomp_live_transport_qos_results(0u, &qos, 1u, &qos_done) == 1u &&
            qos.state == RECOMP_LIVE_QOS_NO_REPLY && qos_done && qos.probes_sent == 5u);
        recomp_live_transport_qos_stop(0u);
    }

    recomp_live_transport_forget(ina_b);
    check("a forgotten peer is not reachable", !reachable(ina_b));
    recomp_live_transport_forget(0u);
    check("a logoff forgets the newest peer", !reachable(newest_ina));

    /* A paired peer forgotten before its path opens has left: no reply, not
       the 50 ms a never-paired search result keeps. */
    {
        const uint32_t leaving_ina = net_ina(0x0a000060u);
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = leaving_ina;
        intro.public_endpoint = recomp_net_addr_from_ipv4(htonl(INADDR_LOOPBACK), htons(9u)); /* nobody answers its punches */
        memcpy(intro.token, PAIR_TOKEN, sizeof intro.token);
        recomp_live_transport_peer(&intro);
        RecompLiveQosEntry qos[1];
        bool qos_done = false;
        check("qos starts on a punching peer", recomp_live_transport_qos_start(0u, &leaving_ina, 1u));
        recomp_live_transport_forget(leaving_ina);
        recomp_live_transport_pump(netplay_now_ms());
        check("a paired peer forgotten before its path is a no-reply entry",
            recomp_live_transport_qos_results(0u, qos, 1u, &qos_done) == 1u &&
            qos[0].state == RECOMP_LIVE_QOS_NO_REPLY && qos[0].rtt_med_ms == 0xffffu && qos_done);
    }
    /* A slot the game only sent to, still waiting for its LPEER, never paired:
       losing it makes it a search result, probed through the matchmaker, and
       with no answer it keeps the shipped 50 ms. */
    {
        const uint32_t asked_ina = net_ina(0x0a000061u);
        RecompLiveQosEntry qos[1];
        bool qos_done = false;
        check("a send claims a slot", recomp_live_transport_guest_send(asked_ina, port_1000,
            (const uint8_t *)"hi", 2u) == 2);
        check("qos starts on a send-only slot", recomp_live_transport_qos_start(0u, &asked_ina, 1u));
        recomp_live_transport_forget(asked_ina);
        const uint64_t asked_t0 = netplay_now_ms();
        for (unsigned i = 0u; i <= 7u; ++i) recomp_live_transport_pump(asked_t0 + (uint64_t)i * 100u);
        while (read_socket(server_socket, packet, sizeof packet, &source, 50u) > 0) { /* its search probes */
        }
        check("a send-only slot that goes keeps the shipped 50 ms",
            recomp_live_transport_qos_results(0u, qos, 1u, &qos_done) == 1u &&
            qos[0].state == RECOMP_LIVE_QOS_FALLBACK && qos[0].rtt_med_ms == 50u && qos_done);
    }
    /* Its LPEER arriving after the start pairs it: losing it then is no reply. */
    {
        const uint32_t late_ina = net_ina(0x0a000062u);
        RecompLiveQosEntry qos[1];
        bool qos_done = false;
        check("a send claims a slot for a late introduction", recomp_live_transport_guest_send(late_ina, port_1000,
            (const uint8_t *)"hi", 2u) == 2);
        check("qos starts before the introduction", recomp_live_transport_qos_start(0u, &late_ina, 1u));
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = late_ina;
        intro.public_endpoint = recomp_net_addr_from_ipv4(htonl(INADDR_LOOPBACK), htons(9u)); /* nobody answers its punches */
        memcpy(intro.token, PAIR_TOKEN, sizeof intro.token);
        recomp_live_transport_peer(&intro);
        recomp_live_transport_pump(netplay_now_ms());
        recomp_live_transport_forget(late_ina);
        recomp_live_transport_pump(netplay_now_ms());
        check("a peer introduced after the start, then lost, is a no-reply entry",
            recomp_live_transport_qos_results(0u, qos, 1u, &qos_done) == 1u &&
            qos[0].state == RECOMP_LIVE_QOS_NO_REPLY && qos_done);
    }

    /* A datagram that fails the token check is not the peer being alive: the
       stalest peer, not the one an impostor named, is what a full table gives
       up. */
    uint8_t older_token[8] = {51u, 52u, 53u, 54u, 55u, 56u, 57u, 58u};
    uint8_t newer_token[8] = {61u, 62u, 63u, 64u, 65u, 66u, 67u, 68u};
    memset(&intro, 0, sizeof intro);
    intro.virtual_ina = net_ina(0x0a000030u);
    intro.public_endpoint = recomp_net_addr_from_ipv4(peer_address.sin_addr.s_addr, peer_address.sin_port);
    memcpy(intro.token, older_token, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    spin_ms(2u);
    intro.virtual_ina = net_ina(0x0a000031u);
    memcpy(intro.token, newer_token, sizeof intro.token);
    recomp_live_transport_peer(&intro);
    spin_ms(2u);
    size = (int)punch_wire(packet, net_ina(0x0a000030u), port_1000, SOCKET_NONCE);
    send_socket(intruder_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    for (unsigned i = 0u; i < 7u; ++i) {
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = net_ina(0x0a000040u + i);
        intro.public_endpoint = recomp_net_addr_from_ipv4(peer_address.sin_addr.s_addr, peer_address.sin_port);
        for (unsigned b = 0u; b < sizeof intro.token; ++b) intro.token[b] = (uint8_t)(0x70u + i + b);
        recomp_live_transport_peer(&intro);
    }
    size = (int)punch_wire(packet, net_ina(0x0a000031u), port_1000, newer_token);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    size = (int)punch_wire(packet, net_ina(0x0a000030u), port_1000, older_token);
    send_socket(peer_socket, &client_endpoint, packet, (size_t)size);
    recomp_live_transport_pump(netplay_now_ms());
    check("a rejected datagram is not activity", reachable(net_ina(0x0a000031u)) &&
        !reachable(net_ina(0x0a000030u)));

    /* --- an LPEER6 peer on IPv6 punches and is reached as an IPv4 one is --- */
    SOCKET peer6_socket = INVALID_SOCKET;
    struct sockaddr_in6 peer6_address;
    if (bind_loopback6(&peer6_socket, &peer6_address)) {
        const uint32_t ina_v6 = net_ina(0x0a000050u);
        struct sockaddr_in6 transport6; /* the transport's dual-stack socket, on ::1 */
        memset(&transport6, 0, sizeof transport6);
        transport6.sin6_family = AF_INET6;
        ((uint8_t *)&transport6.sin6_addr)[15] = 1u;
        transport6.sin6_port = client_endpoint.sin_port;
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = ina_v6;
        intro.public_endpoint.family = 6u;
        memcpy(intro.public_endpoint.bytes, &peer6_address.sin6_addr, 16u);
        intro.public_endpoint.port = peer6_address.sin6_port;
        memcpy(intro.token, PAIR_TOKEN, sizeof intro.token);
        recomp_live_transport_peer(&intro);
        recomp_live_transport_pump(netplay_now_ms() + 1000u);
        size = read_any(peer6_socket, packet, sizeof packet, NULL, 0, 1000u);
        check("an IPv6 endpoint is punched", size > 0 && parse_guest(packet, (size_t)size, &from_ina, &from_port,
            &payload, &payload_size) && parsed_kind == 2u && from_ina == ina_a &&
            memcmp(payload, PAIR_TOKEN, sizeof PAIR_TOKEN) == 0);
        size = (int)punch_wire(packet, ina_v6, port_1000, PAIR_TOKEN);
        send_any(peer6_socket, (const struct sockaddr *)&transport6, sizeof transport6, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms() + 1000u);
        check("its punch sets the IPv6 path", reachable(ina_v6) &&
            !recomp_live_transport_relay(ina_v6));
        while (read_any(peer6_socket, packet, sizeof packet, NULL, 0, 50u) > 0) { /* punches and the answer */
        }
        check("a datagram to the IPv6 peer is taken",
            recomp_live_transport_guest_send(ina_v6, port_1000, (const uint8_t *)"six", 3u) == 3);
        size = read_any(peer6_socket, packet, sizeof packet, NULL, 0, 1000u);
        check("and goes out on the IPv6 path", size > 0 && parse_guest(packet, (size_t)size, &from_ina,
            &from_port, &payload, &payload_size) && parsed_kind == 1u && payload_size == 3u &&
            memcmp(payload, "six", 3u) == 0);
        size = (int)guest_wire(packet, ina_v6, port_1000, (const uint8_t *)"back", 4u);
        send_any(peer6_socket, (const struct sockaddr *)&transport6, sizeof transport6, packet, (size_t)size);
        check("an IPv6 peer's datagram reaches the game", guest_read(data, sizeof data, &from_ina, &from_port) == 4 &&
            from_ina == ina_v6 && memcmp(data, "back", 4u) == 0);
        closesocket(peer6_socket);
    } else {
        puts("SKIP live transport IPv6 peer: no IPv6 loopback");
    }

    /* A peer introduced while local_ina == 0 (logged off) is ignored. */
    {
        const uint32_t logged_off_ina = net_ina(0x0a000062u);
        recomp_live_transport_set_local(0u);
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = logged_off_ina;
        intro.public_endpoint = recomp_net_addr_from_ipv4(upgrade_address.sin_addr.s_addr, upgrade_address.sin_port);
        memcpy(intro.token, UPGRADE_TOKEN, sizeof intro.token);
        recomp_live_transport_peer(&intro);
        recomp_live_transport_pump(netplay_now_ms() + 2000u);
        check("an introduction while logged off is ignored",
            !reachable(logged_off_ina) && !recomp_live_transport_relay(logged_off_ina));
        recomp_live_transport_set_local(ina_a);
    }

    /* Past the 30 s fast upgrade window: an idle relayed peer stops punching,
       an active or rollback-bound relayed peer keeps probing slowly and can
       upgrade back to direct P2P, and binding a new rollback session reopens
       fast upgrade punching immediately. */
    {
        const uint32_t slow_ina = net_ina(0x0a000063u);
        const uint8_t slow_token[8] = {51u, 52u, 53u, 54u, 55u, 56u, 57u, 58u};
        while (read_socket(upgrade_socket, packet, sizeof packet, &source, 20u) > 0) {
        }
        while (read_socket(server_socket, packet, sizeof packet, &client_endpoint, 20u) > 0) {
        }
        memset(&intro, 0, sizeof intro);
        intro.virtual_ina = slow_ina;
        intro.public_endpoint = recomp_net_addr_from_ipv4(upgrade_address.sin_addr.s_addr, upgrade_address.sin_port);
        memcpy(intro.token, slow_token, sizeof intro.token);
        recomp_live_transport_peer(&intro);
        const uint64_t t0 = netplay_now_ms();
        recomp_live_transport_pump(t0 + 2000u);
        check("slow-upgrade peer falls back to relay", recomp_live_transport_relay(slow_ina));
        while (read_socket(upgrade_socket, packet, sizeof packet, &source, 20u) > 0) {
        }
        while (read_socket(server_socket, packet, sizeof packet, &client_endpoint, 20u) > 0) {
        }
        /* Past 30 s with no activity: no stray direct punches. */
        recomp_live_transport_pump(t0 + 40000u);
        check("an idle relayed peer stops punching after 30 s",
            read_socket(upgrade_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        /* Once active again (e.g. bound for a rollback match), fast upgrade punching reopens. */
        static RecompNetplay slow_net;
        memset(&slow_net, 0, sizeof slow_net);
        check("bind rollback to relayed opponent", recomp_live_transport_bind_rollback(slow_ina, &slow_net));
        recomp_live_transport_pump(netplay_now_ms() + 100u);
        size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
        check("binding rollback reopens direct-upgrade punching", size > 0 &&
            parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload, &payload_size) &&
            from_ina == ina_a && parsed_kind == 2u && payload_size == 8u &&
            memcmp(payload, slow_token, 8u) == 0);
        /* Even past 30 s, a bound opponent keeps sending slow periodic probes (every 15 s). */
        const uint64_t t1 = netplay_now_ms();
        recomp_live_transport_pump(t1 + 35000u);
        size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
        check("a bound opponent still probes past 30 s", size > 0 &&
            parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload, &payload_size) &&
            parsed_kind == 2u && payload_size == 8u && memcmp(payload, slow_token, 8u) == 0);
        recomp_live_transport_pump(t1 + 40000u);
        check("slow probes respect the 15 s interval",
            read_socket(upgrade_socket, packet, sizeof packet, &source, QUIET_MS) < 0);
        recomp_live_transport_pump(t1 + 51000u);
        size = read_socket(upgrade_socket, packet, sizeof packet, &source, 1000u);
        check("a slow probe fires again after 15 s", size > 0 &&
            parse_guest(packet, (size_t)size, &from_ina, &from_port, &payload, &payload_size) &&
            parsed_kind == 2u && payload_size == 8u && memcmp(payload, slow_token, 8u) == 0);
        /* A checked answer upgrades the bound opponent straight back to direct P2P. */
        size = (int)punch_wire(packet, slow_ina, port_1000, slow_token);
        packet[size++] = 1u;
        send_socket(upgrade_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        check("slow probe answer upgrades back to direct P2P",
            reachable(slow_ina) && !recomp_live_transport_relay(slow_ina));
        /* A logoff forget(0) discards both already-queued guest datagrams and
           pending datagrams still sitting on the UDP socket without dispatching them. */
        size = (int)guest_wire(packet, slow_ina, port_1000, (const uint8_t *)"stale1", 6u);
        send_socket(upgrade_socket, &client_endpoint, packet, (size_t)size);
        recomp_live_transport_pump(netplay_now_ms());
        /* Send stale2 as a relayed datagram right before logoff: relayed packets skip
           the direct-punch connected check, so without discard_socket() reintroducing
           slow_ina would deliver stale2 immediately on the next pump. */
        size = (int)guest_wire(packet, slow_ina, port_1000, (const uint8_t *)"stale2", 6u);
        size = (int)match_relay(packet + 512, nonce, packet, (size_t)size);
        send_socket(server_socket, &client_endpoint, packet + 512, (size_t)size);
        spin_ms(10u);
        recomp_live_transport_unbind_rollback();
        recomp_live_transport_forget(0u);
        /* Reintroducing the peer must not receive either pre-logoff datagram. */
        recomp_live_transport_peer(&intro);
        recomp_live_transport_pump(netplay_now_ms());
        check("logoff forget discards queued and socket-buffered datagrams",
            guest_read(data, sizeof data, &from_ina, &from_port) < 0);
        recomp_live_transport_forget(0u);
    }

    recomp_live_transport_close();
    check("a closed transport receives nothing", guest_read(data, sizeof data, &from_ina, &from_port) < 0);
    {
        const uint32_t qos_ina = ina_b;
        check("a closed transport starts no qos, which only its pump would settle",
            !recomp_live_transport_qos_start(0u, &qos_ina, 1u));
    }

    /* --- the matchmaker's name is looked up off the frame thread --- */
    while (read_socket(server_socket, packet, sizeof packet, &client_endpoint, 20u) >= 0) {
    }
    const uint16_t server_port = ntohs(server_address.sin_port);
    const size_t named_size = match_request(request, 12u, 9u);
    open_gate(false); /* the lookup blocks, as a slow resolver would */
    recomp_live_transport_set_resolver(slow_resolver);
    check("a named server opens", recomp_live_transport_open("matchmaker.test", server_port));
    const uint64_t asked_at = netplay_now_ms();
    recomp_live_transport_send_server(request, named_size);
    check("a request does not wait for the lookup", netplay_now_ms() - asked_at < 100u);
    recomp_live_transport_send_server(request, named_size);
    check("and none goes out before the name is found", lookups_seen() == 0 &&
        read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);
    open_gate(true);
    /* The client's resend: it goes out once the lookup thread has left the
       lookup, which no call reports, so ask again until something arrives. */
    size = -1;
    for (unsigned tries = 0u; size < 0 && tries < 150u; ++tries) {
        recomp_live_transport_send_server(request, named_size);
        size = read_socket(server_socket, packet, sizeof packet, &client_endpoint, 20u);
    }
    check("the resend after it goes out", lookups_seen() == 1 && size == (int)named_size &&
        memcmp(packet, "D2MM", 4u) == 0 && packet[MATCH_ASKED + 3u] == 9u);

    /* A name that does not resolve is not asked again at once. */
    fail_lookups(true);
    check("a server that will not resolve opens", recomp_live_transport_open("matchmaker.test", server_port));
    recomp_live_transport_send_server(request, named_size);
    lookups_after_wait(2);
    spin_ms(20u); /* the thread records its failure just after the resolver returns */
    recomp_live_transport_send_server(request, named_size);
    recomp_live_transport_send_server(request, named_size);
    check("a failed lookup sends nothing and is not repeated at once", lookups_seen() == 2 &&
        read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);

    /* Closing while a lookup runs leaves it to its thread. */
    fail_lookups(false);
    open_gate(false);
    check("the server opens again", recomp_live_transport_open("matchmaker.test", server_port));
    recomp_live_transport_send_server(request, named_size);
    recomp_live_transport_close();
    open_gate(true);
    check("a lookup outlives the close that dropped it", lookups_after_wait(3) == 3 &&
        read_socket(server_socket, packet, sizeof packet, &client_endpoint, QUIET_MS) < 0);
    recomp_live_transport_set_resolver(NULL);

    /* --- an IPv6 matchmaker address needs no lookup and answers on IPv6 --- */
    SOCKET server6_socket = INVALID_SOCKET;
    struct sockaddr_in6 server6_address, client6;
    if (bind_loopback6(&server6_socket, &server6_address)) {
        check("an IPv6 server opens", recomp_live_transport_open("::1", ntohs(server6_address.sin6_port)));
        recomp_live_transport_send_server(request, named_size);
        size = read_any(server6_socket, packet, sizeof packet, (struct sockaddr *)&client6, sizeof client6, 1000u);
        check("an IPv6 server hears the request", size == (int)named_size && memcmp(packet, "D2MM", 4u) == 0);
        memcpy(nonce, packet + 6u, sizeof nonce);
        const size_t cookie6_size = match_cookie(packet, nonce, COOKIE);
        send_any(server6_socket, (const struct sockaddr *)&client6, sizeof client6, packet, cookie6_size);
        recomp_live_transport_pump(netplay_now_ms());
        size = read_any(server6_socket, packet, sizeof packet, NULL, 0, 1000u);
        check("and its cookie is taken from its IPv6 address", size == (int)named_size &&
            memcmp(packet + 14u, COOKIE, 8u) == 0);
        recomp_live_transport_close();
        closesocket(server6_socket);
    } else {
        puts("SKIP live transport IPv6 matchmaker: no IPv6 loopback");
    }

    if (server_socket != INVALID_SOCKET) closesocket(server_socket);
    if (peer_socket != INVALID_SOCKET) closesocket(peer_socket);
    if (intruder_socket != INVALID_SOCKET) closesocket(intruder_socket);
    if (upgrade_socket != INVALID_SOCKET) closesocket(upgrade_socket);
    if (failures != 0) return 1;
    puts("PASS live transport carries the game's datagrams, the session's rewind log and a bound rollback");
    return 0;
}
