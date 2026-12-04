#include "netplay.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "netplay_wire.h"
#include "platform_random.h"

static void put_pad(uint8_t *out, const RecompInputGamepad *pad)
{
    put16(out, pad->buttons);
    memcpy(out + 2, pad->analog_buttons, RECOMP_INPUT_ANALOG_BUTTON_COUNT);
    put16(out + 10, (uint16_t)pad->thumb_lx);
    put16(out + 12, (uint16_t)pad->thumb_ly);
    put16(out + 14, (uint16_t)pad->thumb_rx);
    put16(out + 16, (uint16_t)pad->thumb_ry);
}

static void get_pad(const uint8_t *in, RecompInputGamepad *pad)
{
    memset(pad, 0, sizeof *pad);
    pad->buttons = get16(in);
    memcpy(pad->analog_buttons, in + 2, RECOMP_INPUT_ANALOG_BUTTON_COUNT);
    pad->thumb_lx = (int16_t)get16(in + 10);
    pad->thumb_ly = (int16_t)get16(in + 12);
    pad->thumb_rx = (int16_t)get16(in + 14);
    pad->thumb_ry = (int16_t)get16(in + 16);
}

/* Bumped when the packet layout changes, so builds that disagree drop each
   other's packets. 2: pads travel as runs of identical ones. */
enum { NETPLAY_VERSION = 2u };

/* Layout: magic, sender's next frame, pads it holds from us, its advantage,
   first pad's frame, pad count, its newest desync check's frame and hash,
   version, then runs of (length, pad) that add up to the pad count. */
size_t recomp_netplay_encode(const RecompNetplay *net, const RecompRollbackSession *s,
    int32_t advantage, uint8_t *packet)
{
    uint32_t first = net->peer_ack;
    if (s->local_count > RECOMP_ROLLBACK_HISTORY && first < s->local_count - RECOMP_ROLLBACK_HISTORY)
        first = s->local_count - RECOMP_ROLLBACK_HISTORY;
    if (first > s->local_count) first = s->local_count;
    uint32_t count = s->local_count - first;
    if (count > RECOMP_NETPLAY_MAX_PADS) count = RECOMP_NETPLAY_MAX_PADS;
    put32(packet, MAGIC);
    put32(packet + 4, s->frame);
    put32(packet + 8, s->remote_count);
    put32(packet + 12, (uint32_t)advantage);
    put32(packet + 16, first);
    const uint32_t newest = (net->check_count + RECOMP_NETPLAY_CHECKS - 1u) % RECOMP_NETPLAY_CHECKS;
    const bool checked = net->check_count != 0u;
    put32(packet + 21, checked ? net->check_frames[newest] : 0u);
    put32(packet + 25, checked ? (uint32_t)net->check_hashes[newest] : 0u);
    put32(packet + 29, checked ? (uint32_t)(net->check_hashes[newest] >> 32) : 0u);
    packet[33] = NETPLAY_VERSION;
    size_t size = RECOMP_NETPLAY_HEADER_BYTES;
    uint32_t written = 0u;
    while (written < count && size + RECOMP_NETPLAY_RUN_BYTES <= RECOMP_NETPLAY_MAX_PACKET) {
        uint8_t *run = packet + size;
        put_pad(run + 1, &s->local[(first + written) % RECOMP_ROLLBACK_HISTORY]);
        uint32_t length = 1u;
        while (written + length < count) {
            uint8_t next[RECOMP_NETPLAY_PAD_BYTES];
            put_pad(next, &s->local[(first + written + length) % RECOMP_ROLLBACK_HISTORY]);
            if (memcmp(next, run + 1, sizeof next) != 0) break;
            ++length;
        }
        run[0] = (uint8_t)length;
        written += length;
        size += RECOMP_NETPLAY_RUN_BYTES;
    }
    /* A packet that is full ends the pads here; the next one repeats the rest. */
    packet[20] = (uint8_t)written;
    return size;
}

bool recomp_netplay_decode(RecompNetplay *net, RecompRollbackSession *s,
    const uint8_t *packet, size_t size)
{
    if (size == 4u && get32(packet) == GOODBYE_MAGIC) {
        net->peer_left = true;
        return true;
    }
    if (size == 4u && get32(packet) == ENDED_MAGIC) {
        net->peer_ended = true;
        return true;
    }
    if (size < RECOMP_NETPLAY_HEADER_BYTES || size > RECOMP_NETPLAY_MAX_PACKET || get32(packet) != MAGIC)
        return false;
    const uint32_t count = packet[20];
    if (packet[33] != NETPLAY_VERSION || count > RECOMP_NETPLAY_MAX_PADS) return false;
    /* The runs must add up to the count and fill the packet exactly. */
    size_t at = RECOMP_NETPLAY_HEADER_BYTES;
    for (uint32_t decoded = 0u; decoded < count; at += RECOMP_NETPLAY_RUN_BYTES) {
        if (size - at < RECOMP_NETPLAY_RUN_BYTES || packet[at] == 0u || packet[at] > count - decoded)
            return false;
        decoded += packet[at];
    }
    if (at != size) return false;
    const uint32_t ack = get32(packet + 8);
    if (ack > s->local_count) return false;
    const uint32_t first = get32(packet + 16);
    const uint32_t frame = get32(packet + 4);
    const int32_t advantage = (int32_t)get32(packet + 12);
    if (!net->peer_seen) net->contact_ms = netplay_now_ms();
    if (!net->peer_seen || frame > net->peer_frame)
        net->peer_samples[net->peer_count++ % RECOMP_NETPLAY_SYNC_FRAMES] = advantage;
    /* Packets can arrive out of order; only newer state moves forward. */
    if (!net->peer_seen || frame >= net->peer_frame) net->peer_frame = frame;
    if (ack > net->peer_ack) {
        /* The newest pad the peer holds was sent once, when it was stamped. */
        const uint64_t sent = net->pad_sent_ms[(ack - 1u) % RECOMP_NETPLAY_MAX_PADS];
        if (ack <= net->pads_stamped && ack + RECOMP_NETPLAY_MAX_PADS > net->pads_stamped &&
            sent >= net->contact_ms) {
            const uint64_t sample = netplay_now_ms() - sent;
            if (net->rtt_known) {
                const uint64_t diff = sample > net->rtt_ms ? sample - net->rtt_ms : net->rtt_ms - sample;
                net->rtt_jitter_ms = (uint32_t)(((uint64_t)net->rtt_jitter_ms * 7u + diff) / 8u);
            } else {
                net->rtt_jitter_ms = 0u;
            }
            net->rtt_ms = net->rtt_known ? (uint32_t)(((uint64_t)net->rtt_ms * 7u + sample) / 8u) : (uint32_t)sample;
            net->rtt_known = true;
        }
        net->peer_ack = ack;
    }
    net->peer_seen = true;
    const uint32_t check_frame = get32(packet + 21);
    if (check_frame > net->peer_check_frame) {
        net->peer_check_frame = check_frame;
        net->peer_check_hash = get32(packet + 25) | (uint64_t)get32(packet + 29) << 32;
    }
    uint32_t i = 0u;
    for (at = RECOMP_NETPLAY_HEADER_BYTES; i < count; at += RECOMP_NETPLAY_RUN_BYTES) {
        RecompInputGamepad pad;
        get_pad(packet + at + 1, &pad);
        for (const uint32_t end = i + packet[at]; i < end; ++i) {
            const uint32_t pad_frame = first + i;
            if (pad_frame < s->remote_count) continue;
            if (pad_frame > s->remote_count || !recomp_rollback_add_remote(s, &pad)) return true;
        }
    }
    return true;
}

static bool open_socket(RecompNetplay *net, uint16_t local_port)
{
    memset(net, 0, sizeof *net);
    net->socket = (uintptr_t)INVALID_SOCKET;
    if (!recomp_platform_random_bytes(net->match.nonce, sizeof net->match.nonce)) return false;
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
#endif
    const SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (handle == INVALID_SOCKET) return false;
    struct sockaddr_in local;
    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    local.sin_port = htons(local_port);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
#ifdef _WIN32
    u_long nonblocking = 1u;
    const bool configured = ioctlsocket(handle, FIONBIO, &nonblocking) == 0;
#else
    const bool configured = fcntl(handle, F_SETFL, fcntl(handle, F_GETFL) | O_NONBLOCK) == 0;
#endif
    if (!configured || bind(handle, (const struct sockaddr *)&local, sizeof local) != 0) {
        closesocket(handle);
        return false;
    }
    net->socket = (uintptr_t)handle;
    return true;
}

bool recomp_netplay_resolve(const char *host, uint32_t *address)
{
    struct addrinfo hints, *found = NULL;
#ifdef _WIN32
    WSADATA data; /* its caller's thread may run before any socket is open */
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
#endif
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    const bool ok = getaddrinfo(host, NULL, &hints, &found) == 0 && found != NULL;
    if (ok) {
        *address = ((const struct sockaddr_in *)(const void *)found->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(found);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return ok;
}

bool recomp_netplay_listen(RecompNetplay *net, uint16_t port)
{
    return open_socket(net, port);
}

void recomp_netplay_close(RecompNetplay *net)
{
    if ((SOCKET)net->socket != INVALID_SOCKET) closesocket((SOCKET)net->socket);
    net->socket = (uintptr_t)INVALID_SOCKET;
}

void recomp_netplay_reset_session(RecompNetplay *net)
{
    const RecompNetplay kept = *net;
    memset(net, 0, sizeof *net);
    net->socket = kept.socket;
    net->peer_address = kept.peer_address;
    net->peer_port = kept.peer_port;
    net->match = kept.match;
}

void netplay_send_raw(const RecompNetplay *net, uint32_t address, uint16_t port,
    const uint8_t *packet, size_t size)
{
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof peer);
    peer.sin_family = AF_INET;
    peer.sin_port = port;
    peer.sin_addr.s_addr = address;
    /* A full send buffer drops this packet; the next one repeats its pads. */
    (void)sendto((SOCKET)net->socket, (const char *)packet, (int)size, 0,
        (const struct sockaddr *)&peer, sizeof peer);
}

/* Sessions whose packets belong to another owner's socket: a Live fight's,
   which live_transport.c routes to the opponent (see netplay_wire.h). */
enum { ROUTED_SESSIONS = 4u };
static struct {
    RecompNetplay *net;
    RecompNetplayRoute route;
} routes[ROUTED_SESSIONS];

static const RecompNetplayRoute *route_of(const RecompNetplay *net)
{
    for (unsigned i = 0u; i < ROUTED_SESSIONS; ++i)
        if (routes[i].net == net) return &routes[i].route;
    return NULL;
}

bool netplay_set_route(RecompNetplay *net, const RecompNetplayRoute *route)
{
    for (unsigned i = 0u; i < ROUTED_SESSIONS; ++i) {
        if (routes[i].net != net) continue;
        if (route == NULL)
            routes[i].net = NULL;
        else
            routes[i].route = *route;
        return true;
    }
    if (route == NULL) return true;
    for (unsigned i = 0u; i < ROUTED_SESSIONS; ++i) {
        if (routes[i].net != NULL) continue;
        routes[i].net = net;
        routes[i].route = *route;
        return true;
    }
    return false;
}

/* A session packet: through the route's owner when Live bound one, else
   straight to the peer this socket holds. */
static void send_session(const RecompNetplay *net, const uint8_t *packet, size_t size)
{
    const RecompNetplayRoute *route = route_of(net);
    if (route != NULL)
        route->send(net, packet, size);
    else
        netplay_send_raw(net, net->peer_address, net->peer_port, packet, size);
}

void recomp_netplay_send(RecompNetplay *net, const RecompRollbackSession *s, int32_t advantage)
{
    uint8_t packet[RECOMP_NETPLAY_MAX_PACKET];
    const size_t size = recomp_netplay_encode(net, s, advantage, packet);
    const uint32_t sent_end = get32(packet + 16) + packet[20];
    const uint64_t now = netplay_now_ms();
    for (; net->pads_stamped < sent_end; ++net->pads_stamped)
        net->pad_sent_ms[net->pads_stamped % RECOMP_NETPLAY_MAX_PADS] = now;
    send_session(net, packet, size);
}

void recomp_netplay_send_goodbye(const RecompNetplay *net, bool leaving)
{
    uint8_t packet[4];
    put32(packet, leaving ? GOODBYE_MAGIC : ENDED_MAGIC);
    for (int i = 0; i < 3; ++i) send_session(net, packet, sizeof packet);
}

/* The next queued packet's size, or -1 when none is left. A routed session
   asks its owner's queue; otherwise the socket's own datagrams arrive here. */
int netplay_receive_from(RecompNetplay *net, uint8_t *packet, size_t capacity,
    struct sockaddr_in *from)
{
    const RecompNetplayRoute *route = route_of(net);
    if (route != NULL) return route->receive(net, packet, capacity, from);
    uint8_t raw[RECOMP_NETPLAY_MAX_PACKET + 1u];
    for (;;) {
        SocketLength from_size = sizeof *from;
        int size = (int)recvfrom((SOCKET)net->socket, (char *)raw, (int)sizeof raw, 0,
            (struct sockaddr *)from, &from_size);
        /* Windows reports an ICMP port-unreachable from an earlier send as a
           failed receive, and a datagram longer than any packet here as a
           failure where others cut it. */
        if (size < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE) continue;
#endif
            return -1;
        }
        if (from->sin_family != AF_INET) continue;
        if ((size_t)size > capacity) size = (int)capacity;
        memcpy(packet, raw, (size_t)size);
        return size;
    }
}

bool netplay_from_peer(const RecompNetplay *net, const struct sockaddr_in *from)
{
    return from->sin_addr.s_addr == net->peer_address && from->sin_port == net->peer_port;
}

uint64_t netplay_now_ms(void)
{
    /* Monotonic, so a system clock change cannot end a session or stall its retries. */
#ifdef _WIN32
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (frequency.QuadPart == 0 && !QueryPerformanceFrequency(&frequency)) return 0u;
    if (frequency.QuadPart <= 0) return 0u;
    QueryPerformanceCounter(&counter);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart * 1000 +
        counter.QuadPart % frequency.QuadPart * 1000 / frequency.QuadPart);
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0u;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

void recomp_netplay_receive(RecompNetplay *net, RecompRollbackSession *s)
{
    uint8_t packet[RECOMP_NETPLAY_MAX_PACKET + 1u];
    struct sockaddr_in from;
    int size;
    while ((size = netplay_receive_from(net, packet, sizeof packet, &from)) >= 0)
        if (netplay_from_peer(net, &from)) (void)recomp_netplay_decode(net, s, packet, (size_t)size);
}

uint32_t recomp_netplay_wait_frames(RecompNetplay *net, int32_t advantage)
{
    enum { N = RECOMP_NETPLAY_SYNC_FRAMES };
    net->local_samples[net->local_count++ % N] = advantage;
    if (net->cooldown != 0u) {
        --net->cooldown;
        return 0u;
    }
    if (net->local_count < N || net->peer_count < N) return 0u;
    int32_t difference = 0;
    for (uint32_t i = 0u; i < N; ++i) difference += net->local_samples[i] - net->peer_samples[i];
    if (difference <= 0) return 0u;
    /* Half the averaged difference, rounded to the nearest frame. */
    const int32_t wait = (difference + (int32_t)N) / (int32_t)(2u * N);
    if (wait <= 0) return 0u;
    const uint32_t frames = wait > (int32_t)RECOMP_ROLLBACK_WINDOW ? RECOMP_ROLLBACK_WINDOW : (uint32_t)wait;
    /* The wait is spread over the frames that follow, and the peer then needs
       a round trip to report the new advantage. */
    net->cooldown = RECOMP_NETPLAY_SYNC_FRAMES + frames * RECOMP_NETPLAY_SLEW_FRAMES;
    return frames;
}

uint64_t recomp_netplay_slew_step(uint64_t *slew, uint32_t wait, uint64_t interval)
{
    /* A quarter frame rounded up, so the step never rounds to zero and
       frames * SLEW steps always clear frames * interval ticks. */
    const uint64_t chunk =
        (interval + RECOMP_NETPLAY_SLEW_FRAMES - 1u) / RECOMP_NETPLAY_SLEW_FRAMES;
    *slew += (uint64_t)wait * interval;
    const uint64_t step = *slew < chunk ? *slew : chunk;
    *slew -= step;
    return step;
}

uint64_t recomp_netplay_sync_slew(RecompNetplay *net, int32_t advantage, uint64_t interval)
{
    enum { N = RECOMP_NETPLAY_SYNC_FRAMES, M = RECOMP_NETPLAY_MICRO_SYNC_FRAMES };
    net->local_samples[net->local_count++ % N] = advantage;
    if (net->cooldown != 0u) {
        --net->cooldown;
        return 0u;
    }
    if (interval == 0u || net->local_count < M || net->peer_count < M) return 0u;
    int64_t difference = 0;
    for (uint32_t k = 0u; k < M; ++k) {
        const uint32_t li = (net->local_count - 1u - k) % N;
        const uint32_t pi = (net->peer_count - 1u - k) % N;
        difference += (int64_t)net->local_samples[li] - (int64_t)net->peer_samples[pi];
    }
    if (difference <= 0) return 0u;
    /* Cap before multiplying by interval so extreme advantages cannot overflow uint64_t. */
    const int64_t max_diff = (int64_t)(2u * M * RECOMP_ROLLBACK_WINDOW);
    if (difference > max_diff) difference = max_diff;
    /* difference * interval / (2 * M), saturating on overflow for any uint64_t interval. */
    const uint64_t divisor = 2u * M;
    const uint64_t whole = (uint64_t)difference / divisor;
    const uint64_t remainder = (uint64_t)difference % divisor;
    const uint64_t tail = remainder * (interval / divisor) + (remainder * (interval % divisor)) / divisor;
    const uint64_t base = whole != 0u && interval > UINT64_MAX / whole ? UINT64_MAX : whole * interval;
    const uint64_t lead = base == UINT64_MAX || tail > UINT64_MAX - base ? UINT64_MAX : base + tail;
    /* Ignore sub-quarter-frame jitter so quiet links never oscillate. */
    if (lead < interval / 4u) return 0u;
    const uint64_t chunk = interval / RECOMP_NETPLAY_MICRO_SLEW_DIV +
        (interval % RECOMP_NETPLAY_MICRO_SLEW_DIV != 0u);
    const uint32_t drain = (uint32_t)(lead / chunk + (lead % chunk != 0u));
    net->cooldown = M + drain;
    return lead;
}

uint64_t recomp_netplay_micro_slew_step(uint64_t *slew, uint64_t add_ticks, uint64_t interval)
{
    if (interval == 0u) return 0u;
    const uint64_t chunk = interval / RECOMP_NETPLAY_MICRO_SLEW_DIV +
        (interval % RECOMP_NETPLAY_MICRO_SLEW_DIV != 0u);
    *slew = add_ticks > UINT64_MAX - *slew ? UINT64_MAX : *slew + add_ticks;
    const uint64_t step = *slew < chunk ? *slew : chunk;
    *slew -= step;
    return step;
}

uint32_t recomp_netplay_input_delay_for(uint32_t rtt_ms, uint32_t jitter_ms, uint32_t hidden_frames)
{
    /* The other side should predict at most hidden_frames: half the effective
       round trip in frames, rounded up, plus the frame a pad waits to be sent.
       Jitter counts twice so the delay covers a slow pad, not only the average. */
    enum { MOST = 4u };
    if (rtt_ms >= 1000u || jitter_ms >= 500u) return MOST;
    const uint32_t effective = rtt_ms + 2u * jitter_ms;
    if (effective >= 1000u) return MOST;
    const uint32_t predicted = (effective * 60u + 1999u) / 2000u + 1u;
    if (predicted <= hidden_frames) return 0u;
    return predicted - hidden_frames > MOST ? MOST : predicted - hidden_frames;
}

uint32_t recomp_netplay_input_delay(uint32_t rtt_ms)
{
    /* Keeps the default 2-frame hidden budget with zero jitter. At input delay 2
       on a 100 ms round trip both sides kept 60 Hz, and at 0 they fell behind
       (docs/rollback-netcode.md).
       shortcut: the default budget is the development machine's; derive it from
       measured rerun cost if slower PCs still drop below 60 Hz. */
    return recomp_netplay_input_delay_for(rtt_ms, 0u, 2u);
}

uint32_t recomp_netplay_lockstep_delay(uint32_t rtt_ms)
{
    /* Lockstep runs no frame before the other side's pad for it arrives, so
       each pad is sent this far ahead: half the round trip in frames, rounded
       up, plus the frame a pad waits to be sent. */
    if (rtt_ms >= 1000u) return RECOMP_ROLLBACK_WINDOW;
    const uint32_t frames = (rtt_ms * 60u + 1999u) / 2000u + 1u;
    return frames > RECOMP_ROLLBACK_WINDOW ? RECOMP_ROLLBACK_WINDOW : frames;
}

bool recomp_netplay_parse_delay(const char *text, uint32_t *delay)
{
    /* strtoul alone reads "abc" as 0 and "-1" as a wrapped, huge value, so
       only a plain decimal number counts. The caller keeps the adaptive delay
       for anything else. */
    if (text == NULL || text[0] < '0' || text[0] > '9') return false;
    errno = 0;
    char *end = NULL;
    const unsigned long value = strtoul(text, &end, 10);
    if (errno != 0 || end == NULL || *end != '\0') return false;
    *delay = value > RECOMP_ROLLBACK_WINDOW ? RECOMP_ROLLBACK_WINDOW : (uint32_t)value;
    return true;
}

void recomp_netplay_add_check(RecompNetplay *net, uint32_t frame, uint64_t hash)
{
    net->check_frames[net->check_count % RECOMP_NETPLAY_CHECKS] = frame;
    net->check_hashes[net->check_count % RECOMP_NETPLAY_CHECKS] = hash;
    ++net->check_count;
}

bool recomp_netplay_own_check(const RecompNetplay *net, uint64_t *mine)
{
    for (uint32_t i = 0u; net->peer_check_frame != 0u && i < RECOMP_NETPLAY_CHECKS; ++i) {
        if (net->check_frames[i] != net->peer_check_frame) continue;
        *mine = net->check_hashes[i];
        return true;
    }
    return false;
}
