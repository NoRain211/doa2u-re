/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Live client against the byte vectors in tools/live_vectors.json: the
   Python server generated each request and answer, so this test proves the C
   client sends the same bytes and reads the same answers. The transport
   (live_transport.c) stands in here, so the test needs no socket. */
#include "ed25519.h"
#include "live_backend.h"
#include "live_client.h"
#include "live_identity.h"
#include "live_transport.h"
#include "matchmaker_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- the transport stand-in --- */

enum { CAPTURED = 8u, MAX_ANSWERS = 8u, MAX_REQUESTS = 4u };

static uint8_t captured[CAPTURED][RECOMP_LIVE_PACKET_BYTES];
static size_t captured_size[CAPTURED];
static unsigned captured_count;
static RecompLiveServerHandler server_handler;
static uint8_t test_nonce[8];
static uint8_t test_cookie[8];
static uint8_t asked[RECOMP_LIVE_PACKET_BYTES]; /* the transport's last request, for its one retry */
static size_t asked_size;
static uint32_t local_ina;

/* A virtual address as the guest holds it: the number the wire carries
   (10.1.0.3 is 0x0a010003), as four octets in order. */
static uint32_t net_ina(uint32_t number)
{
    const uint8_t bytes[4] = {(uint8_t)(number >> 24), (uint8_t)(number >> 16), (uint8_t)(number >> 8),
        (uint8_t)number};
    uint32_t value;
    memcpy(&value, bytes, sizeof value);
    return value;
}
static RecompLivePeerIntro last_intro;
static unsigned intro_count;

/* What live_transport.c does with a request: write this socket's nonce and the
   server's cookie, keep it, and send it. The client leaves those 16 bytes zero. */
void recomp_live_transport_send_server(const uint8_t *packet, size_t size)
{
    if (size < MATCH_ASKED || size > RECOMP_LIVE_PACKET_BYTES) return;
    memcpy(asked, packet, size);
    memcpy(asked + MATCH_HEADER, test_nonce, sizeof test_nonce);
    memcpy(asked + MATCH_BODY, test_cookie, sizeof test_cookie);
    asked_size = size;
    if (captured_count >= CAPTURED) return;
    memcpy(captured[captured_count], asked, size);
    captured_size[captured_count++] = size;
}

void recomp_live_transport_set_server_handler(RecompLiveServerHandler handler)
{
    server_handler = handler;
}

/* What live_transport.c does with an answer: only the server knows this
   socket's nonce, a COOKIE answer is its to handle (the last request goes out
   again once with the new cookie), and the rest reach the Live client. */
static void feed(const uint8_t *packet, size_t size)
{
    if (size < MATCH_ASKED || packet[4] != MATCH_VERSION) return;
    if (memcmp(packet, MATCH_MAGIC, sizeof MATCH_MAGIC) != 0) return;
    if (memcmp(packet + MATCH_HEADER, test_nonce, sizeof test_nonce) != 0) return;
    if (packet[5] == MATCH_COOKIE) {
        if (size != MATCH_ASKED) return;
        memcpy(test_cookie, packet + MATCH_BODY, sizeof test_cookie);
        if (asked_size == 0u) return;
        if (captured_count < CAPTURED) {
            memcpy(captured[captured_count], asked, asked_size);
            memcpy(captured[captured_count] + MATCH_BODY, test_cookie, sizeof test_cookie);
            captured_size[captured_count++] = asked_size;
        }
        asked_size = 0u; /* once */
        return;
    }
    if (server_handler != NULL) server_handler(packet, size);
}

void recomp_live_transport_peer(const RecompLivePeerIntro *intro)
{
    if (intro == NULL) return;
    last_intro = *intro;
    ++intro_count;
}

void recomp_live_transport_set_local(uint32_t virtual_ina)
{
    local_ina = virtual_ina;
}

/* The socket's LAN endpoint, which the vectors' runs leave unknown. */
static bool lan_known;
static uint32_t lan_address;
static uint16_t lan_port;

bool recomp_live_transport_local_endpoint(uint32_t *address, uint16_t *port)
{
    *address = lan_known ? lan_address : 0u;
    *port = lan_known ? lan_port : 0u;
    return lan_known;
}

static unsigned forget_calls;
static uint32_t forget_ina;

/* The players the transport has heard from, which end a CONNECT's repeats. */
static uint32_t heard_inas[4];

bool recomp_live_transport_heard(uint32_t virtual_ina)
{
    for (unsigned i = 0u; i < 4u; ++i)
        if (heard_inas[i] == virtual_ina && virtual_ina != 0u) return true;
    return false;
}

void recomp_live_transport_forget(uint32_t virtual_ina)
{
    ++forget_calls;
    forget_ina = virtual_ina;
}

/* --- the vectors --- */

/* tools/live_vectors.json: one step per exchange the Python server generated,
   which covers every kind the client sends or reads. */
enum { VECTOR_STEPS = 27u };

typedef struct Step {
    char call[24];
    unsigned kind;
    uint8_t requests[MAX_REQUESTS][RECOMP_LIVE_PACKET_BYTES];
    size_t request_sizes[MAX_REQUESTS];
    unsigned request_count;
    uint8_t answers[MAX_ANSWERS][RECOMP_LIVE_PACKET_BYTES];
    size_t answer_sizes[MAX_ANSWERS];
    unsigned answer_count;
    unsigned slots[RECOMP_LIVE_SESSION_SLOTS];
    uint8_t attrs[64];
    size_t attrs_size;
    uint8_t kid[8];
    bool has_kid;
    unsigned long long xuid;
    bool has_xuid;
    unsigned long long xuids[8];
    unsigned xuid_count;
    unsigned long long ina;
    bool has_ina;
    unsigned long long pivot;
    RecompLiveStat stats[RECOMP_LIVE_MAX_STAT_ATTRS];
    unsigned stat_count;
    unsigned board, first, count, state, op, answer, type, board_total;
    unsigned long long destination, port;
} Step;

static const char *document;
static int failures;

static void check(const char *name, bool ok)
{
    if (ok) return;
    fprintf(stderr, "FAIL %s\n", name);
    ++failures;
}

static int hexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char *findKey(const char *object, const char *key)
{
    char pattern[64];
    snprintf(pattern, sizeof pattern, "\"%s\"", key);
    const char *at = strstr(object, pattern);
    if (at == NULL) return NULL;
    at = strchr(at + strlen(pattern), ':');
    if (at == NULL) return NULL;
    ++at;
    while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t') ++at;
    return at;
}

static size_t readHex(const char *value, uint8_t *out, size_t capacity)
{
    if (value == NULL || *value != '"') return (size_t)-1;
    ++value;
    size_t count = 0u;
    while (*value != '"' && *value != '\0') {
        const int high = hexDigit(value[0]), low = hexDigit(value[1]);
        if (high < 0 || low < 0 || count == capacity) return (size_t)-1;
        out[count++] = (uint8_t)(high << 4 | low);
        value += 2;
    }
    return count;
}

static unsigned long long readNumber(const char *object, const char *key, unsigned long long fallback)
{
    const char *value = findKey(object, key);
    return value != NULL && *value != 'n' ? strtoull(value, NULL, 10) : fallback;
}

static size_t readString(const char *object, const char *key, char *out, size_t capacity)
{
    const char *value = findKey(object, key);
    if (value == NULL || *value != '"') return 0u;
    ++value;
    size_t count = 0u;
    while (*value != '"' && *value != '\0' && count + 1u < capacity) out[count++] = *value++;
    out[count] = '\0';
    return count;
}

static unsigned readHexList(const char *object, const char *key, uint8_t list[][RECOMP_LIVE_PACKET_BYTES],
    size_t *sizes, unsigned capacity)
{
    const char *at = findKey(object, key);
    unsigned count = 0u;
    if (at == NULL || *at != '[') return 0u;
    ++at;
    for (;;) {
        while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t' || *at == ',') ++at;
        if (*at != '"' || count == capacity) return count;
        const size_t size = readHex(at, list[count], RECOMP_LIVE_PACKET_BYTES);
        if (size == (size_t)-1) return count;
        sizes[count++] = size;
        at = strchr(at + 1u, '"'); /* the value's closing quote */
        if (at == NULL) return count;
        ++at;
    }
}

/* A step's [[id, type, value], ...] list, the same stats the Python server
   wrote and answered with. */
static unsigned readStatList(const char *object, const char *key, RecompLiveStat *out, unsigned capacity)
{
    const char *at = findKey(object, key);
    unsigned count = 0u;
    if (at == NULL || *at != '[') return 0u;
    ++at;
    for (;;) {
        while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t' || *at == ',') ++at;
        if (*at != '[' || count == capacity) return count;
        ++at;
        unsigned long long values[3] = {0u, 0u, 0u};
        for (unsigned i = 0u; i < 3u; ++i) {
            while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t') ++at;
            char *end = NULL;
            values[i] = strtoull(at, &end, 10);
            if (end == at) return count;
            at = end;
            while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t') ++at;
            if (*at == ',') ++at;
        }
        while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t') ++at;
        if (*at != ']') return count;
        ++at;
        out[count].id = (uint16_t)values[0];
        out[count].type = (uint8_t)values[1];
        out[count].value = (int64_t)values[2];
        ++count;
    }
}

static unsigned readNumberList(const char *object, const char *key, unsigned long long *out, unsigned capacity)
{
    const char *at = findKey(object, key);
    unsigned count = 0u;
    if (at == NULL || *at != '[') return 0u;
    ++at;
    for (;;) {
        while (*at == ' ' || *at == '\n' || *at == '\r' || *at == '\t' || *at == ',') ++at;
        if (*at == ']' || *at == '\0' || count == capacity) return count;
        char *end = NULL;
        out[count++] = strtoull(at, &end, 10);
        at = end;
    }
}

/* The next object in the steps array, or NULL at its end. */
static const char *nextStep(const char **cursor, char *copy, size_t capacity)
{
    const char *at = *cursor;
    while (*at != '\0' && *at != '{' && *at != ']') ++at;
    if (*at != '{') {
        *cursor = at;
        return NULL;
    }
    unsigned depth = 0u;
    size_t length = 0u;
    for (; *at != '\0'; ++at) {
        if (length + 1u >= capacity) return NULL;
        copy[length++] = *at;
        if (*at == '{') ++depth;
        else if (*at == '}' && --depth == 0u) {
            ++at;
            break;
        }
    }
    copy[length] = '\0';
    *cursor = at;
    return copy;
}

static void parseStep(const char *object, Step *step)
{
    memset(step, 0, sizeof *step);
    readString(object, "call", step->call, sizeof step->call);
    step->kind = (unsigned)readNumber(object, "kind", 0u);
    step->request_count = readHexList(object, "requests", step->requests, step->request_sizes, MAX_REQUESTS);
    step->answer_count = readHexList(object, "answers", step->answers, step->answer_sizes, MAX_ANSWERS);
    unsigned long long numbers[RECOMP_LIVE_SESSION_SLOTS];
    const unsigned slot_count = readNumberList(object, "slots", numbers, RECOMP_LIVE_SESSION_SLOTS);
    for (unsigned i = 0u; i < slot_count && i < RECOMP_LIVE_SESSION_SLOTS; ++i) step->slots[i] = (unsigned)numbers[i];
    const size_t attrs = readHex(findKey(object, "attrs"), step->attrs, sizeof step->attrs);
    step->attrs_size = attrs == (size_t)-1 ? 0u : attrs;
    step->has_kid = readHex(findKey(object, "kid"), step->kid, sizeof step->kid) == 8u;
    step->has_xuid = findKey(object, "xuid") != NULL;
    step->xuid = readNumber(object, "xuid", 0u);
    step->xuid_count = readNumberList(object, "xuids", step->xuids, 8u);
    step->has_ina = findKey(object, "ina") != NULL;
    step->ina = readNumber(object, "ina", 0u);
    step->pivot = readNumber(object, "pivot", 0u);
    step->stat_count = readStatList(object, "stats", step->stats, RECOMP_LIVE_MAX_STAT_ATTRS);
    step->board = (unsigned)readNumber(object, "board", 0u);
    step->board_total = (unsigned)readNumber(object, "board_total", 0u);
    step->first = (unsigned)readNumber(object, "first", 0u);
    step->count = (unsigned)readNumber(object, "count", 0u);
    step->state = (unsigned)readNumber(object, "state", 0u);
    step->op = (unsigned)readNumber(object, "op", 0u);
    step->answer = (unsigned)readNumber(object, "answer", 0u);
    step->type = (unsigned)readNumber(object, "type", 0u);
    step->destination = readNumber(object, "destination", 0u);
    step->port = readNumber(object, "port", 0u);
}

/* --- the transcript --- */

static const RecompLiveBackend *backend;
static char transcript_digest[65];
static char transcript_tag[16];

/* Feeds each answer, then checks every packet the client sent against its vector. */
static bool sameRequest(const Step *step, unsigned index)
{
    if (captured_size[index] != step->request_sizes[index]) {
        fprintf(stderr, "  request %u is %zu bytes, the vector %zu\n", index, captured_size[index],
            step->request_sizes[index]);
        return false;
    }
    for (size_t i = 0u; i < captured_size[index]; ++i) {
        if (captured[index][i] == step->requests[index][i]) continue;
        fprintf(stderr, "  request %u differs at byte %zu: %02x, the vector %02x\n", index, i, captured[index][i],
            step->requests[index][i]);
        return false;
    }
    return true;
}

static bool replay(const Step *step)
{
    bool ok = true;
    for (unsigned i = 0u; i < step->answer_count; ++i) feed(step->answers[i], step->answer_sizes[i]);
    if (captured_count < step->request_count) return false;
    /* The last step's push makes the client ask for its friend list again. */
    if (captured_count > step->request_count && strcmp(step->call, "push") != 0) ok = false;
    for (unsigned i = 0u; i < step->request_count; ++i)
        if (!sameRequest(step, i)) ok = false;
    return ok;
}

static bool done(RecompLiveRequest request)
{
    uint32_t hresult = 0u;
    return backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_DONE && hresult == 0u;
}

static uint32_t read32be(const uint8_t *in);

/* The CONNECT request's header, nonce and cookie, which a LIVE_RELAY repeats. */
static uint8_t connect_asked[MATCH_ASKED];

/* A LIVE_RELAY and the RELAY it becomes, at the offsets live_transport.c uses:
   the cookie ends at MATCH_ASKED, a relay's datagram starts at MATCH_BODY, and
   the guest header is "D2GD", version, then the sender's ina and port,
   big-endian. */
static void checkRelayVector(const Step *step)
{
    if (!strcmp(step->call, "live_relay")) {
        const uint8_t *packet = step->requests[0];
        check("live_relay is one request", step->request_count == 1u && step->answer_count == 0u &&
            step->request_sizes[0] > MATCH_ASKED + 4u + 11u);
        check("live_relay carries the client's header and cookie", packet[5] == MATCH_LIVE_RELAY &&
            memcmp(packet, connect_asked, 5u) == 0 &&
            memcmp(packet + MATCH_HEADER, connect_asked + MATCH_HEADER, MATCH_ASKED - MATCH_HEADER) == 0);
        check("live_relay names its destination", read32be(packet + MATCH_ASKED) == (uint32_t)step->destination);
        check("live_relay carries a guest datagram", memcmp(packet + MATCH_ASKED + 4u, "D2GD", 4u) == 0 &&
            (packet[35] << 8 | packet[36]) == (int)step->port);
    } else {
        const uint8_t *packet = step->answers[0];
        check("the forward is one answer", step->answer_count == 1u && step->request_count == 0u &&
            step->answer_sizes[0] > MATCH_BODY + 11u);
        check("the forward is a RELAY", memcmp(packet, MATCH_MAGIC, sizeof MATCH_MAGIC) == 0 &&
            packet[4] == MATCH_VERSION && packet[5] == MATCH_RELAY);
        check("the forward stamps the sender", memcmp(packet + MATCH_BODY, "D2GD", 4u) == 0 &&
            read32be(packet + 19u) == (uint32_t)step->ina && (packet[23] << 8 | packet[24]) == (int)step->port);
    }
}

static void runStep(Step *step, uint64_t now)
{
    const char *call = step->call;
    RecompLiveRequest request = 0u;
    captured_count = 0u;
    if (!strcmp(call, "live_relay") || !strcmp(call, "live_relay_forward")) {
        checkRelayVector(step);
        return;
    }
    if (!strcmp(call, "connect") && step->request_count != 0u && step->request_sizes[0] >= sizeof connect_asked)
        memcpy(connect_asked, step->requests[0], sizeof connect_asked);
    if (!strcmp(call, "logon")) {
        request = backend->logon(backend->self);
    } else if (!strcmp(call, "session_create")) {
        request = backend->session_create(backend->self, step->slots, step->attrs, (uint32_t)step->attrs_size);
    } else if (!strcmp(call, "session_update")) {
        request = backend->session_update(backend->self, step->kid, step->slots, step->attrs,
            (uint32_t)step->attrs_size);
    } else if (!strcmp(call, "session_delete")) {
        request = backend->session_delete(backend->self, step->kid);
    } else if (!strcmp(call, "search")) {
        request = backend->search(backend->self, 0u, NULL, 0u);
    } else if (!strcmp(call, "find")) {
        request = backend->find(backend->self, step->kid);
    } else if (!strcmp(call, "connect")) {
        backend->connect(backend->self, net_ina((uint32_t)step->ina));
    } else if (!strcmp(call, "friends")) {
        request = backend->friends_enumerate(backend->self);
    } else if (!strcmp(call, "friend_request")) {
        request = backend->friend_request(backend->self, step->xuid);
    } else if (!strcmp(call, "friend_answer")) {
        request = backend->friend_answer(backend->self, step->xuid, (RecompLiveAnswer)step->answer);
    } else if (!strcmp(call, "friend_remove")) {
        request = backend->friend_remove(backend->self, step->xuid);
    } else if (!strcmp(call, "game_invite")) {
        request = backend->game_invite(backend->self, step->kid, step->xuids, step->xuid_count);
    } else if (!strcmp(call, "revoke_invite")) {
        request = backend->revoke_invite(backend->self, step->kid, step->xuids, step->xuid_count);
    } else if (!strcmp(call, "answer_invite")) {
        request = backend->answer_invite(backend->self, step->xuid, (RecompLiveAnswer)step->answer);
    } else if (!strcmp(call, "presence")) {
        backend->presence(backend->self, step->state, step->kid);
        recomp_live_client_tick(now + 1u); /* the heartbeat goes out at once */
    } else if (!strcmp(call, "members")) {
        backend->members(backend->self, step->kid, step->xuids, step->xuid_count);
        recomp_live_client_tick(now + 1u); /* MEMBERS goes out at once */
    } else if (!strcmp(call, "mutes")) {
        request = backend->mutelist(backend->self);
    } else if (!strcmp(call, "feedback")) {
        request = backend->feedback(backend->self, step->xuid, step->type);
    } else if (!strcmp(call, "stat_write") || !strcmp(call, "stat_write_group7")) {
        request = backend->stat_write(backend->self, step->board, step->xuid, step->stats, step->stat_count);
    } else if (!strcmp(call, "stat_read") || !strcmp(call, "stat_read_group7")) {
        uint64_t xuids[8];
        for (unsigned i = 0u; i < step->xuid_count; ++i) xuids[i] = step->xuids[i];
        request = backend->stat_read(backend->self, step->board, xuids, step->xuid_count);
    } else if (!strcmp(call, "leaders") || !strcmp(call, "leaders_group7")) {
        request = backend->leader_enumerate(backend->self, step->board, step->pivot, step->first, step->count);
    } else if (!strcmp(call, "push")) {
        /* only the answers matter: a push is the server's */
    } else {
        check("a known step", false);
        return;
    }
    check(call, replay(step));
    if (strcmp(call, "connect") == 0) {
        check("connect introduces the player", intro_count == 1u && last_intro.virtual_ina == net_ina((uint32_t)step->ina));
        return;
    }
    if (strcmp(call, "presence") == 0 || strcmp(call, "members") == 0) return; /* not requests the game polls */
    if (strcmp(call, "push") == 0) return;
    check(call, done(request));
    if (!strcmp(call, "logon")) {
        RecompLiveUser user;
        check("logon keeps the address", backend->local_user(backend->self, &user) && local_ina == net_ina(0x0a010003u) &&
            user.address.virtual_ina == net_ina(0x0a010003u) && user.address.port == 1000u && user.address.mac[1] == 0x50u);
        const uint8_t ten_1_0_3[4] = {10u, 1u, 0u, 3u};
        check("the logon address holds 10.1.0.3 in order", memcmp(&user.address.virtual_ina, ten_1_0_3, 4u) == 0);
    } else if (!strcmp(call, "session_create") || !strcmp(call, "session_update")) {
        uint8_t kid[8] = {0u};
        if (step->has_kid) memcpy(kid, step->kid, 8u);
        else if (step->answer_count != 0u && step->answer_sizes[0] >= 30u)
            memcpy(kid, step->answers[0] + MATCH_BODY + 8u, 8u); /* a SESSION_OK body: request, hresult, kid */
        RecompLiveSessionId id;
        check("session id", backend->session_id(backend->self, request, &id) && memcmp(id.kid, kid, 8u) == 0);
    } else if (!strcmp(call, "search") || !strcmp(call, "find")) {
        RecompLiveSession sessions[RECOMP_LIVE_MAX_RESULTS];
        check("search rows", backend->results(backend->self, request, sessions, RECOMP_LIVE_MAX_RESULTS) ==
            step->answer_count);
    } else if (!strcmp(call, "friends")) {
        RecompLiveFriend friends[RECOMP_LIVE_MAX_FRIENDS];
        check("friend rows", backend->friends(backend->self, friends, RECOMP_LIVE_MAX_FRIENDS) == step->answer_count);
    } else if (!strcmp(call, "mutes")) {
        uint64_t mutes[RECOMP_LIVE_MAX_MUTES];
        check("mute rows", backend->mutes(backend->self, mutes, RECOMP_LIVE_MAX_MUTES) == 2u);
    } else if (!strcmp(call, "stat_read") || !strcmp(call, "stat_read_group7") ||
        !strcmp(call, "leaders") || !strcmp(call, "leaders_group7")) {
        static RecompLiveLeaderRow rows[RECOMP_LIVE_MAX_LEADER_ROWS];
        const uint32_t count = backend->stat_results(backend->self, request, rows, RECOMP_LIVE_MAX_LEADER_ROWS);
        check("stat rows", count >= 1u && count <= step->answer_count);
        check("board total", backend->leader_total(backend->self, request) == step->board_total);
        if (!strcmp(call, "stat_read_group7") || !strcmp(call, "leaders_group7")) {
            check("group 7 row is whole", count == 1u && rows[0].stat_count == 61u &&
                rows[0].stats[0].id == 0u && rows[0].stats[59].id == 59u &&
                rows[0].stats[60].id == 0xfffeu && rows[0].stats[60].value == 1234567890123ll);
        }
    } else if (!strcmp(call, "answer_invite")) {
        RecompLiveFriend from;
        check("the accepted invite", backend->accepted_invite(backend->self, &from) && from.xuid == step->xuid &&
            memcmp(from.session_kid, step->kid, 8u) == 0);
    }
    backend->release(backend->self, request);
}

/* --- pushes, heartbeats and hostile answers --- */

static uint32_t read32be(const uint8_t *in)
{
    return (uint32_t)in[0] << 24 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 8 | in[3];
}

/* An answer's body, as the matchmaker's packet carries it after the nonce. */
static void feed_body(uint8_t kind, const uint8_t *body, size_t size)
{
    uint8_t packet[RECOMP_LIVE_PACKET_BYTES];
    if (MATCH_BODY + size > sizeof packet) return;
    memcpy(packet, MATCH_MAGIC, sizeof MATCH_MAGIC);
    packet[4] = MATCH_VERSION;
    packet[5] = kind;
    memcpy(packet + MATCH_HEADER, test_nonce, sizeof test_nonce);
    if (size != 0u) memcpy(packet + MATCH_BODY, body, size);
    feed(packet, MATCH_BODY + size);
}

static uint64_t read64be(const uint8_t *in)
{
    return (uint64_t)read32be(in) << 32 | read32be(in + 4u);
}

/* The test matchmaker's Ed25519 seed, which signs its ED_NONCE answers: the
   string's first 32 bytes. */
static const uint8_t server_seed[RECOMP_ED25519_SEED_BYTES + 1u] = "the test matchmaker's own seed!!";

/* Where the last logon or heartbeat the client sent is in captured, or
   captured_count when there is none: CHALLENGE, ED_CHALLENGE or HEARTBEAT.
   A heartbeat's MEMBERS goes out after it. */
static unsigned last_logon(void)
{
    for (unsigned i = captured_count; i-- > 0u;) {
        const uint8_t kind = captured[i][5];
        if (kind == LIVE_CHALLENGE || kind == LIVE_ED_CHALLENGE || kind == LIVE_HEARTBEAT) return i;
    }
    return captured_count;
}

static uint32_t challenge_id(void)
{
    const unsigned at = last_logon();
    return at < captured_count ? read32be(captured[at] + MATCH_ASKED) : 0u;
}

/* An ED_NONCE body for the last ED_CHALLENGE, naming status and xuid, signed
   with seed: request, status, xuid, the nonce (0x5a bytes), server key, sig. */
static void ed_nonce_for(uint8_t body[125], uint8_t status, uint64_t xuid, const uint8_t seed[RECOMP_ED25519_SEED_BYTES])
{
    static const char label[] = "doa2u-nonce";
    uint8_t message[11u + 16u + 12u + 1u];
    const unsigned at = last_logon();
    memset(body, 0, 125u);
    if (at >= captured_count) return;
    memcpy(body, captured[at] + MATCH_ASKED, 4u);
    body[4] = status;
    for (unsigned i = 0u; i < 8u; ++i) body[5u + i] = (uint8_t)(xuid >> (56u - 8u * i));
    memset(body + 13u, 0x5a, 16u);
    recomp_ed25519_public_key(seed, body + 29u);
    memcpy(message, label, 11u);
    memcpy(message + 11u, body + 13u, 16u);
    memcpy(message + 27u, body, 4u); /* request */
    memcpy(message + 31u, body + 5u, 8u); /* XUID */
    message[39] = status;
    recomp_ed25519_sign(seed, message, sizeof message, body + 61u);
}

static void ed_nonce_body(uint8_t body[125], bool registered, const uint8_t seed[RECOMP_ED25519_SEED_BYTES])
{
    const unsigned at = last_logon();
    if (at >= captured_count) {
        memset(body, 0, 125u);
        return;
    }
    ed_nonce_for(body, registered ? 1u : 0u, read64be(captured[at] + MATCH_ASKED + 4u), seed);
}

/* The matchmaker's side of a logon: a NONCE for the CHALLENGE the client sent
   last (a signed ED_NONCE for an ED_CHALLENGE), which makes it send its LOGON,
   then that LOGON's LOGGED. A HEARTBEAT is answered with its LOGGED alone. */
static void answer_logon(bool registered, uint32_t hresult, uint32_t virtual_ina)
{
    uint8_t nonce[21], ed_nonce[125], logged[28];
    const unsigned at = last_logon();
    if (at >= captured_count) return;
    const uint8_t kind = captured[at][5];
    const uint32_t id = read32be(captured[at] + MATCH_ASKED);
    if (kind == LIVE_CHALLENGE) {
        memset(nonce, 0x5a, sizeof nonce);
        put32be(nonce, id);
        nonce[4] = registered ? 1u : 0u;
        feed_body(LIVE_NONCE, nonce, sizeof nonce);
    } else if (kind == LIVE_ED_CHALLENGE) {
        ed_nonce_body(ed_nonce, registered, server_seed);
        feed_body(LIVE_ED_NONCE, ed_nonce, sizeof ed_nonce);
    }
    memset(logged, 0, sizeof logged);
    put32be(logged, id);
    put32be(logged + 4u, hresult);
    put32be(logged + 8u, virtual_ina);
    feed_body(LIVE_LOGGED, logged, sizeof logged);
}

/* A push: type, the player it is about, and an invite's session id. */
static void push_body(uint8_t body[17], uint8_t type, uint64_t xuid)
{
    memset(body, 0, 17u);
    body[0] = type;
    for (unsigned i = 0u; i < 8u; ++i) body[1u + i] = (uint8_t)(xuid >> (56u - 8u * i));
}

/* A FRIEND answer holding no row: request id, index, total. */
static void friend_empty_body(uint8_t body[46], uint32_t id)
{
    memset(body, 0, 46u);
    put32be(body, id);
    body[5] = 0u; /* total */
}

static void checkPushSlots(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the push test", backend != NULL);
    recomp_live_client_tick(1000u);
    unsigned answered = 0u;
    for (unsigned push = 0u; push < 20u; ++push) {
        uint8_t body[17];
        push_body(body, 1u, 0x0009000000000010ull + push);
        captured_count = 0u;
        feed_body(LIVE_PUSH, body, sizeof body); /* PUSH */
        if (captured_count != 1u) continue; /* the re-enumeration is on its way */
        uint8_t answer[46];
        friend_empty_body(answer, read32be(captured[0] + MATCH_ASKED));
        feed_body(LIVE_FRIEND, answer, sizeof answer); /* FRIEND, no rows: the slot is free again */
        ++answered;
        recomp_live_client_tick(1100u + push * 100u);
    }
    check("every push asked for the friend list", answered == 20u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    check("a logon still finds a slot after 20 pushes", request != 0u && captured_count == 1u);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

/* The HMAC account's heartbeat, a whole logon every 5 s: an identity without
   an Ed25519 key, or a run that fell back to it. */
static void checkHeartbeat(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    copy.ed_xuid = 0u;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the heartbeat test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    check("a logon asks for a challenge first", request != 0u && captured_count == 1u &&
        captured[0][5] == LIVE_CHALLENGE);
    answer_logon(false, 0u, 0x0a010009u);
    /* The matchmaker has no account for this XUID: the one LOGON that carries the proof. */
    check("a new XUID registers with its proof", captured_count == 2u && captured[1][5] == LIVE_LOGON &&
        read32be(captured[1] + MATCH_ASKED) == read32be(captured[0] + MATCH_ASKED) &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) == 0);
    check("the logon answer names the player", done(request) && local_ina == net_ina(0x0a010009u));
    backend->release(backend->self, request);
    /* 5 s on, the heartbeat is a logon of its own: its CHALLENGE goes again
       until the NONCE comes, and its LOGON answers that nonce. MEMBERS goes
       with every heartbeat, empty outside a session, so a lost one is said again. */
    captured_count = 0u;
    recomp_live_client_tick(6000u);
    check("a heartbeat asks for a challenge", captured_count == 2u && captured[0][5] == LIVE_CHALLENGE);
    check("and says its empty MEMBERS", captured[1][5] == LIVE_MEMBERS &&
        captured_size[1] == MATCH_ASKED + 4u + 9u && captured[1][MATCH_ASKED + 12u] == 0u);
    recomp_live_client_tick(6500u);
    check("and again while no nonce came", captured_count == 3u && captured[2][5] == LIVE_CHALLENGE &&
        read32be(captured[2] + MATCH_ASKED) == read32be(captured[0] + MATCH_ASKED));
    answer_logon(true, 0u, 0x0a01000au);
    uint8_t message[16u + 1u + 12u + 96u], answer[RECOMP_LIVE_HMAC_BYTES];
    memset(message, 0x5a, 16u); /* answer_logon's nonce */
    message[16] = LIVE_LOGON;
    memcpy(message + 17u, captured[3] + MATCH_ASKED, 12u);        /* request id, XUID */
    memcpy(message + 29u, captured[3] + MATCH_ASKED + 44u, 96u); /* everything after the answer */
    check("a heartbeat answers the nonce with its key", captured_count == 4u && captured[3][5] == LIVE_LOGON &&
        captured_size[3] == MATCH_ASKED + 140u && recomp_live_hmac(copy.key, message, sizeof message, answer) &&
        memcmp(captured[3] + MATCH_ASKED + 12u, answer, sizeof answer) == 0);
    check("a heartbeat answer is adopted", local_ina == net_ina(0x0a01000au));
    /* A NONCE said again finds the heartbeat done, and nothing more goes out until the next one. */
    uint8_t nonce[21];
    memset(nonce, 0x5a, sizeof nonce);
    memcpy(nonce, captured[3] + MATCH_ASKED, 4u);
    captured_count = 0u;
    feed_body(LIVE_NONCE, nonce, sizeof nonce);
    recomp_live_client_tick(7000u);
    check("an answered heartbeat is over", captured_count == 0u);
    recomp_live_client_tick(11000u);
    check("the next heartbeat is 5 s on", captured_count == 2u && captured[0][5] == LIVE_CHALLENGE &&
        captured[1][5] == LIVE_MEMBERS);
    const unsigned before = forget_calls;
    backend->logoff(backend->self);
    check("a logoff forgets every peer", forget_calls == before + 1u && forget_ina == 0u);
    /* A signed-off client sends no more heartbeats. */
    captured_count = 0u;
    recomp_live_client_tick(60000u);
    recomp_live_client_tick(120000u);
    check("a logoff stops the heartbeat", captured_count == 0u);
    recomp_live_client_detach();
}

/* With a LAN endpoint known, a logon says it at once and each heartbeat
   again, after MEMBERS: request id, address, port, all as the wire has them. */
static void checkLanEndpoint(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    copy.ed_xuid = 0u;
    const uint8_t address[4] = {192u, 168u, 1u, 20u};
    memcpy(&lan_address, address, sizeof address);
    lan_port = (uint16_t)(0xBA << 8 | 0x55); /* 0xBA55 in memory order, as a network-order port */
    lan_known = true;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the LAN endpoint test", backend != NULL);
    recomp_live_client_tick(1000u);
    const RecompLiveRequest request = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a01000bu);
    backend->release(backend->self, request);
    captured_count = 0u;
    recomp_live_client_tick(1100u);
    uint8_t port_bytes[2];
    memcpy(port_bytes, &lan_port, sizeof port_bytes);
    check("a logon says its LAN endpoint", captured_count == 1u && captured[0][5] == LIVE_LAN_ENDPOINT &&
        captured_size[0] == MATCH_ASKED + 10u && memcmp(captured[0] + MATCH_ASKED + 4u, address, 4u) == 0 &&
        memcmp(captured[0] + MATCH_ASKED + 8u, port_bytes, 2u) == 0);
    captured_count = 0u;
    recomp_live_client_tick(1200u);
    check("and only once until the heartbeat", captured_count == 0u);
    recomp_live_client_tick(6200u);
    check("a heartbeat says it again", captured_count == 3u && captured[0][5] == LIVE_CHALLENGE &&
        captured[1][5] == LIVE_MEMBERS && captured[2][5] == LIVE_LAN_ENDPOINT);
    answer_logon(true, 0u, 0x0a01000bu);
    lan_known = false;
    captured_count = 0u;
    recomp_live_client_tick(11300u);
    static const uint8_t zero_lan[6] = {0u};
    check("losing the LAN endpoint sends zero to clear it", captured_count == 3u &&
        captured[2][5] == LIVE_LAN_ENDPOINT && memcmp(captured[2] + MATCH_ASKED + 4u, zero_lan, 6u) == 0);
    answer_logon(true, 0u, 0x0a01000bu);
    captured_count = 0u;
    recomp_live_client_tick(16400u);
    check("a still-unknown LAN endpoint repeats the zero clear", captured_count == 3u &&
        captured[2][5] == LIVE_LAN_ENDPOINT && memcmp(captured[2] + MATCH_ASKED + 4u, zero_lan, 6u) == 0);
    backend->logoff(backend->self);
    recomp_live_client_detach();
}

static void checkStatTypes(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the stat test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->leader_enumerate(backend->self, 1u, 0u, 0u, 5u);
    check("the stat test asks for a board", request != 0u && captured_count == 1u);
    uint8_t body[43u + 3u * 11u];
    memset(body, 0, sizeof body);
    put32be(body, read32be(captured[0] + MATCH_ASKED));
    body[9] = 1u;                     /* total rows */
    put32be(body + 10u, 1u);          /* board total */
    body[42] = 3u;                    /* stats */
    const uint8_t stats[3][11] = {
        {0x00u, 0x01u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 7u},
        {0x00u, 0x02u, 4u, 0u, 0u, 0u, 0u, 0u, 0u, 0x12u, 0x34u}, /* a string: not a number */
        {0x00u, 0x03u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 9u},
    };
    memcpy(body + 43u, stats, sizeof stats);
    feed_body(LIVE_STATROW, body, sizeof body); /* STATROW */
    static RecompLiveLeaderRow rows[RECOMP_LIVE_MAX_LEADER_ROWS];
    check("the stat test has its row", done(request) &&
        backend->stat_results(backend->self, request, rows, RECOMP_LIVE_MAX_LEADER_ROWS) == 1u);
    check("the numeric stats cross", rows[0].stat_count == 3u && rows[0].stats[0].type == 1u &&
        rows[0].stats[0].value == 7 && rows[0].stats[2].type == 2u && rows[0].stats[2].value == 9);
    check("a string stat is zeroed", rows[0].stats[1].type == 0u && rows[0].stats[1].value == 0);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

static void checkGroupChildren(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the group test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const uint8_t kid[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    const uint64_t xuids[8] = {0x0009000000000101ull, 0x0009000000000102ull, 0x0009000000000103ull,
        0x0009000000000104ull, 0x0009000000000105ull, 0x0009000000000106ull, 0x0009000000000107ull,
        0x0009000000000108ull};
    const RecompLiveRequest head = backend->game_invite(backend->self, kid, xuids, 8u);
    check("a group sends one invite per friend", head != 0u && captured_count == 8u);
    for (unsigned i = 0u; i < captured_count; ++i) {
        uint8_t body[8];
        put32be(body, read32be(captured[i] + MATCH_ASKED));
        put32be(body + 4u, 0u);
        feed_body(LIVE_DONE, body, sizeof body); /* DONE */
    }
    check("the group settles", done(head));
    backend->release(backend->self, head);
    /* Eight slots were held by the group; the table is whole again. */
    RecompLiveRequest extra[16];
    unsigned available = 0u;
    for (unsigned i = 0u; i < 16u; ++i) {
        extra[i] = backend->mutelist(backend->self);
        if (extra[i] != 0u) ++available;
    }
    check("releasing a group frees its children", available == 16u);
    for (unsigned i = 0u; i < 16u; ++i)
        if (extra[i] != 0u) backend->release(backend->self, extra[i]);
    recomp_live_client_detach();
}

/* A group invite is all or nothing: when the table cannot hold every friend,
   it sends nothing rather than inviting the ones that fit as if all had gone. */
static void checkInviteNeedsEverySlot(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the short-table invite test", backend != NULL);
    recomp_live_client_tick(1000u);
    /* 26 mutes hold 26 of the 32 slots, so six are free. */
    RecompLiveRequest held[26];
    unsigned held_count = 0u;
    for (unsigned i = 0u; i < 26u; ++i) {
        held[i] = backend->mutelist(backend->self);
        if (held[i] != 0u) ++held_count;
    }
    check("26 asks hold 26 slots", held_count == 26u);
    const uint8_t kid[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    const uint64_t xuids[8] = {0x0009000000000201ull, 0x0009000000000202ull, 0x0009000000000203ull,
        0x0009000000000204ull, 0x0009000000000205ull, 0x0009000000000206ull, 0x0009000000000207ull,
        0x0009000000000208ull};
    captured_count = 0u;
    const RecompLiveRequest refused = backend->game_invite(backend->self, kid, xuids, 8u);
    check("a group larger than the free slots sends nothing", refused == 0u && captured_count == 0u);
    captured_count = 0u;
    const RecompLiveRequest fits = backend->game_invite(backend->self, kid, xuids, 6u);
    check("a group that fits still sends every invite", fits != 0u && captured_count == 6u);
    backend->release(backend->self, fits);
    for (unsigned i = 0u; i < held_count; ++i) backend->release(backend->self, held[i]);
    recomp_live_client_detach();
}

/* --- retries, timeouts, cookies and the identity file --- */

static void checkRetriesAndTimeout(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the timing test", backend != NULL);
    recomp_live_client_tick(1000u); /* the runner's frame clock has run by now */
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    captured_count = 0u;
    recomp_live_client_tick(1500u); /* the first 500 ms: sent again */
    check("a request goes out every 500 ms", captured_count == 1u);
    uint32_t hresult = 0u;
    check("a request waits for its answer",
        backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_PENDING);
    recomp_live_client_tick(6000u); /* 5 s from the first send */
    check("a request fails after 5 s",
        backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_FAILED && hresult == 0x800705B4u);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

/* How many of the packets the client sent in this step were one kind. */
static unsigned captured_kind(uint8_t kind)
{
    unsigned count = 0u;
    for (unsigned i = 0u; i < captured_count; ++i)
        if (captured[i][5] == kind) ++count;
    return count;
}

/* A push's friend ask that never gets an answer must free the flag its timeout
   ends it with: the next push asks again instead of believing an enumeration
   is still on its way. */
static void checkPushAfterTimeout(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the timed-out push test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    uint8_t body[17];
    push_body(body, 1u, 0x0009000000000020ull);
    feed_body(LIVE_PUSH, body, sizeof body); /* PUSH: the client asks for the friend list */
    check("a push asks for the friend list", captured_count == 1u && captured_kind(LIVE_FRIENDS) == 1u);
    captured_count = 0u;
    recomp_live_client_tick(7000u); /* 5 s from the ask, and no answer came */
    check("the unanswered ask stops", captured_kind(LIVE_FRIENDS) == 0u);
    push_body(body, 1u, 0x0009000000000021ull);
    feed_body(LIVE_PUSH, body, sizeof body); /* PUSH */
    check("a push after the timeout asks again", captured_count == 1u && captured_kind(LIVE_FRIENDS) == 1u);
    uint8_t answer[46];
    friend_empty_body(answer, read32be(captured[0] + MATCH_ASKED));
    feed_body(LIVE_FRIEND, answer, sizeof answer); /* FRIEND, no rows: the slot is free again */
    recomp_live_client_detach();
}

/* A CONNECT repeats with its first request id until the pair's LPEER arrives,
   and a host that learns a joiner from an unasked LPEER answers with one. */
static void checkConnectRetry(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the connect test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest logon = backend->logon(backend->self);
    uint8_t body[28];
    answer_logon(false, 0u, 0x0a010001u);
    check("the connect test logs on", done(logon));
    backend->release(backend->self, logon);

    captured_count = 0u;
    backend->connect(backend->self, net_ina(0x0a010002u));
    check("the first datagram asks for a pairing", captured_count == 1u && captured[0][5] == LIVE_CONNECT &&
        read32be(captured[0] + MATCH_ASKED) != 0u && read32be(captured[0] + MATCH_ASKED + 4u) == 0x0a010002u);
    const uint32_t id = read32be(captured[0] + MATCH_ASKED);
    const size_t size = captured_size[0];
    captured_count = 0u;
    recomp_live_client_tick(1500u);
    check("half a second does not repeat the connect", captured_kind(LIVE_CONNECT) == 0u);
    recomp_live_client_tick(2000u);
    check("a second repeats the connect with its id", captured_count == 1u && captured_kind(LIVE_CONNECT) == 1u &&
        read32be(captured[0] + MATCH_ASKED) == id && captured_size[0] == size &&
        memcmp(captured[0] + MATCH_HEADER, test_nonce, sizeof test_nonce) == 0);

    /* The pair's introduction does not end the asks: the other side's LPEER
       may be the one lost, and each repeat has the server send it again. */
    const unsigned intros = intro_count;
    memset(body, 0, sizeof body);
    put32be(body, 0x0a010002u);
    feed_body(LIVE_LPEER, body, 25u); /* LPEER */
    check("the pair's LPEER reaches the transport",
        intro_count == intros + 1u && last_intro.virtual_ina == net_ina(0x0a010002u));
    captured_count = 0u;
    recomp_live_client_tick(4000u);
    check("the LPEER alone does not end the connect", captured_kind(LIVE_CONNECT) == 1u &&
        read32be(captured[0] + MATCH_ASKED) == id);
    /* Hearing the other player does. */
    heard_inas[0] = net_ina(0x0a010002u);
    captured_count = 0u;
    recomp_live_client_tick(5000u);
    check("hearing the player ends the connect", captured_kind(LIVE_CONNECT) == 0u);
    /* The other side's own CONNECT sends this pairing's LPEER again: this side
       already asked, so answering would start a ping-pong of CONNECTs. */
    captured_count = 0u;
    feed_body(LIVE_LPEER, body, 25u);
    check("a repeated LPEER does not connect back", captured_kind(LIVE_CONNECT) == 0u);

    /* The joiner's LPEER reaches this side without a CONNECT of its own. */
    memset(body, 0, sizeof body);
    put32be(body, 0x0a010004u);
    feed_body(LIVE_LPEER, body, 25u); /* LPEER */
    check("an unasked LPEER answers with a connect", captured_count == 1u && captured_kind(LIVE_CONNECT) == 1u &&
        read32be(captured[0] + MATCH_ASKED + 4u) == 0x0a010004u && read32be(captured[0] + MATCH_ASKED) != id);
    captured_count = 0u;
    recomp_live_client_tick(6100u);
    check("and repeats it while it is unanswered", captured_kind(LIVE_CONNECT) == 1u);
    feed_body(LIVE_LPEER, body, 25u); /* the answer to this side's CONNECT: the same introduction */
    heard_inas[1] = net_ina(0x0a010004u);
    captured_count = 0u;
    recomp_live_client_tick(8000u);
    check("an answered host does not ask again", captured_kind(LIVE_CONNECT) == 0u);

    /* The transport asks again when a player it sends to falls silent: a fresh
       request id, since the old answer may name a dead endpoint. */
    captured_count = 0u;
    backend->connect(backend->self, net_ina(0x0a010002u));
    check("a silent player is asked for again", captured_count == 1u && captured_kind(LIVE_CONNECT) == 1u &&
        read32be(captured[0] + MATCH_ASKED + 4u) == 0x0a010002u && read32be(captured[0] + MATCH_ASKED) != id);

    /* A rematch: the old pairing lapsed and the joiner's CONNECT made a new
       one. The host answers that once, so the new pairing is two-sided too. */
    memset(body, 0, sizeof body);
    put32be(body, 0x0a010004u);
    memset(body + 16u, 0x5a, 8u); /* a new pair token */
    captured_count = 0u;
    feed_body(LIVE_LPEER, body, 25u);
    check("a new pairing with a known player connects back", captured_kind(LIVE_CONNECT) == 1u &&
        read32be(captured[0] + MATCH_ASKED + 4u) == 0x0a010004u);
    captured_count = 0u;
    feed_body(LIVE_LPEER, body, 25u);
    check("and the same pairing again does not", captured_kind(LIVE_CONNECT) == 0u);

    /* LPEER6: the public and LAN endpoints as family, 16 address bytes and
       port, then the pair token and the relay flag. */
    uint8_t body6[51];
    memset(body6, 0, sizeof body6);
    put32be(body6, 0x0a010006u);
    body6[4] = 6u; /* 2001:db8::1 port 47701 */
    body6[5] = 0x20u;
    body6[6] = 0x01u;
    body6[7] = 0x0du;
    body6[8] = 0xb8u;
    body6[20] = 1u;
    body6[21] = 0xbau;
    body6[22] = 0x55u;
    body6[23] = 4u; /* an IPv4 endpoint in the first 4 bytes: 192.168.0.9 port 1234 */
    body6[24] = 192u;
    body6[25] = 168u;
    body6[27] = 9u;
    body6[40] = 0x04u;
    body6[41] = 0xd2u;
    memset(body6 + 42u, 0x66, 8u);
    const unsigned intros6 = intro_count;
    feed_body(LIVE_LPEER6, body6, sizeof body6 - 1u);
    check("a short LPEER6 is dropped", intro_count == intros6);
    feed_body(LIVE_LPEER6, body6, sizeof body6);
    check("an LPEER6 reaches the transport with its IPv6 endpoint", intro_count == intros6 + 1u &&
        last_intro.virtual_ina == net_ina(0x0a010006u) && last_intro.public_endpoint.family == 6u &&
        memcmp(last_intro.public_endpoint.bytes, body6 + 5u, 16u) == 0 &&
        memcmp(&last_intro.public_endpoint.port, body6 + 21u, 2u) == 0 && last_intro.lan_endpoint.family == 4u &&
        memcmp(last_intro.lan_endpoint.bytes, body6 + 24u, 4u) == 0 &&
        memcmp(&last_intro.lan_endpoint.port, body6 + 40u, 2u) == 0 && last_intro.token[0] == 0x66u &&
        !last_intro.relay);
    memset(body6 + 4u, 0, 38u); /* the relay bridging an IPv4 player: no endpoints */
    body6[50] = 1u;
    feed_body(LIVE_LPEER6, body6, sizeof body6);
    check("an LPEER6 on the relay names no endpoint", last_intro.relay && last_intro.public_endpoint.family == 0u &&
        last_intro.public_endpoint.port == 0u && last_intro.lan_endpoint.family == 0u);

    /* A late LPEER arriving after logoff is ignored: it must neither introduce
       a peer with local_ina == 0 nor send a CONNECT back. */
    backend->logoff(backend->self);
    const unsigned intros_after_logoff = intro_count;
    captured_count = 0u;
    memset(body, 0, sizeof body);
    put32be(body, 0x0a010005u);
    feed_body(LIVE_LPEER, body, 25u);
    check("a late LPEER while logged off is ignored",
        intro_count == intros_after_logoff && captured_kind(LIVE_CONNECT) == 0u);

    /* Log back on so the detach-while-logged-on check still runs. */
    captured_count = 0u;
    const RecompLiveRequest relogon = backend->logon(backend->self);
    answer_logon(true, 0u, 0x0a010001u);
    check("relogon after logoff succeeds", done(relogon));
    backend->release(backend->self, relogon);
    memset(heard_inas, 0, sizeof heard_inas);
    captured_count = 0u;
    recomp_live_client_detach();
    static const uint8_t no_kid[8] = {0u};
    check("detaching logs off with a zero session id", captured_count == 1u && captured[0][5] == 16u &&
        memcmp(captured[0] + 26u, no_kid, 8u) == 0);
}

/* A heartbeat's error answer signs the account out, as a refused logon leaves
   it signed out. */
static void checkHeartbeatRefused(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    copy.ed_xuid = 0u; /* the HMAC account's heartbeat is a logon; checkEdLogon has the HEARTBEAT's */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the refused heartbeat test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010009u);
    check("the refused heartbeat test logs on", done(request) && local_ina == net_ina(0x0a010009u));
    backend->release(backend->self, request);
    const unsigned before = forget_calls;
    captured_count = 0u;
    recomp_live_client_tick(6000u); /* the heartbeat's CHALLENGE */
    answer_logon(true, 0x80070005u, 0u); /* E_ACCESSDENIED */
    check("a refused heartbeat signs the account out",
        forget_calls == before + 1u && forget_ina == 0u && local_ina == 0u);
    captured_count = 0u;
    recomp_live_client_tick(12000u);
    check("and ends the heartbeats", captured_count == 0u);
    recomp_live_client_detach();
}

static void checkCookie(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    memset(test_cookie, 0, sizeof test_cookie);
    asked_size = 0u;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the cookie test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    check("a first request carries no cookie", captured_count == 1u && captured[0][MATCH_BODY] == 0u);
    /* The transport wrote the nonce and kept the request; the client left both zero. */
    check("the transport writes the nonce", memcmp(captured[0] + MATCH_HEADER, test_nonce, sizeof test_nonce) == 0);
    uint8_t cookie[MATCH_ASKED];
    memcpy(cookie, captured[0], MATCH_BODY);
    cookie[5] = MATCH_COOKIE; /* the COOKIE answer */
    for (unsigned i = 0u; i < 8u; ++i) cookie[MATCH_BODY + i] = (uint8_t)(0xa0u + i);
    feed(cookie, sizeof cookie); /* the COOKIE answer, header and nonce and all */
    check("a cookie answer sends the ask again", captured_count == 2u &&
        memcmp(captured[1] + MATCH_BODY, cookie + MATCH_BODY, sizeof test_cookie) == 0 &&
        memcmp(captured[1] + MATCH_HEADER, test_nonce, sizeof test_nonce) == 0 &&
        captured_size[1] == captured_size[0]);
    feed(cookie, sizeof cookie);
    check("the cookie retry happens once", captured_count == 2u);
    /* An answer for another socket's nonce is not the server's. */
    uint8_t forged[MATCH_ASKED];
    memcpy(forged, captured[0], MATCH_BODY);
    forged[4] = MATCH_VERSION;
    forged[5] = LIVE_DONE; /* a DONE with request 0 */
    forged[MATCH_HEADER] ^= 0xffu;
    memset(forged + MATCH_BODY, 0, 8u);
    feed(forged, sizeof forged);
    uint32_t hresult = 0u;
    check("a packet without this nonce is dropped",
        backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_PENDING &&
        captured_count == 2u);
    backend->release(backend->self, request);
}

static bool writeFile(const char *path, const uint8_t *bytes, size_t size)
{
    FILE *file = fopen(path, "wb");
    if (file == NULL) return false;
    const bool wrote = fwrite(bytes, 1, size, file) == size;
    fclose(file);
    return wrote;
}

/* The NONCE the matchmaker, or someone sending as it, answers the client's
   last CHALLENGE with. */
static void answer_challenge(bool registered)
{
    uint8_t nonce[21];
    memset(nonce, 0x5a, sizeof nonce);
    put32be(nonce, challenge_id());
    nonce[4] = registered ? 1u : 0u;
    feed_body(LIVE_NONCE, nonce, sizeof nonce);
}

/* Whether the server list holds exactly these bytes. */
static bool serversHold(const char *path, const char *text)
{
    char held[256] = {0};
    FILE *file = fopen(path, "rb");
    if (file == NULL) return text == NULL;
    const size_t got = fread(held, 1, sizeof held - 1u, file);
    fclose(file);
    return text != NULL && got == strlen(text) && memcmp(held, text, got) == 0;
}

/* Two FRIENDS requests in flight (the guest's, then another): a push asks for
   nothing more until the last one is out, however each one ends. */
static void checkOverlappingFriends(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the overlapping friends test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest first = backend->friends_enumerate(backend->self);
    const RecompLiveRequest second = backend->friends_enumerate(backend->self);
    check("two friend lists are asked", first != 0u && second != 0u && first != second && captured_count == 2u);
    uint8_t body[17], answer[46];
    push_body(body, 1u, 0x0009000000000030ull);
    captured_count = 0u;
    feed_body(LIVE_PUSH, body, sizeof body);
    check("a push waits for both", captured_count == 0u);
    friend_empty_body(answer, first);
    feed_body(LIVE_FRIEND, answer, sizeof answer);
    check("the first answer is in", done(first));
    feed_body(LIVE_PUSH, body, sizeof body);
    check("a push still waits for the second", captured_count == 0u);
    backend->release(backend->self, first); /* a finished request is not counted again */
    feed_body(LIVE_PUSH, body, sizeof body);
    check("and releasing the first changes nothing", captured_count == 0u);
    backend->release(backend->self, second); /* released before it was answered */
    feed_body(LIVE_PUSH, body, sizeof body);
    check("a push asks once both are gone", captured_count == 1u && captured_kind(LIVE_FRIENDS) == 1u);
    recomp_live_client_detach();
}

/* A LOGGED's gamertag is cut at its own length byte, whatever follows it. */
static void checkLoggedTagLength(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the tag length test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest request = backend->logon(backend->self);
    const uint32_t id = challenge_id();
    uint8_t nonce[21], logged[28];
    memset(nonce, 0x5a, sizeof nonce);
    put32be(nonce, id);
    nonce[4] = 1u;
    feed_body(LIVE_NONCE, nonce, sizeof nonce);
    memset(logged, 0, sizeof logged);
    put32be(logged, id);
    put32be(logged + 8u, 0x0a010009u);
    logged[12] = 3u;
    memcpy(logged + 13u, "ABCDEFG", 7u); /* bytes past the length are not the name */
    feed_body(LIVE_LOGGED, logged, sizeof logged);
    RecompLiveUser user;
    check("the logon is done", done(request));
    check("the tag stops at its length", backend->local_user(backend->self, &user) &&
        strcmp(user.gamertag, "ABC") == 0);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

/* A request's rows are not cleared with its slot: a later request in the same
   slot sees only what its own answer wrote, and a row that never came is not
   passed off as one that did. */
static void checkRowsAfterReuse(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    static RecompLiveLeaderRow rows[RECOMP_LIVE_MAX_LEADER_ROWS];
    uint8_t body[43u + 3u * 11u];
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for the row reuse test", backend != NULL);
    recomp_live_client_tick(1000u);

    captured_count = 0u;
    RecompLiveRequest request = backend->leader_enumerate(backend->self, 1u, 0u, 0u, 5u);
    memset(body, 0, sizeof body);
    put32be(body, read32be(captured[0] + MATCH_ASKED));
    body[9] = 1u;
    body[42] = 3u;
    memcpy(body + 22u, "OLDNAME", 7u);
    for (unsigned i = 0u; i < 3u; ++i) {
        body[43u + i * 11u + 1u] = (uint8_t)(i + 1u);
        body[43u + i * 11u + 2u] = 1u;
        body[43u + i * 11u + 10u] = 0x77u;
    }
    feed_body(LIVE_STATROW, body, sizeof body);
    check("the poisoning row is in", done(request) &&
        backend->stat_results(backend->self, request, rows, RECOMP_LIVE_MAX_LEADER_ROWS) == 1u &&
        rows[0].stat_count == 3u);
    backend->release(backend->self, request);

    captured_count = 0u;
    request = backend->leader_enumerate(backend->self, 1u, 0u, 0u, 5u);
    memset(body, 0, sizeof body);
    put32be(body, read32be(captured[0] + MATCH_ASKED));
    body[9] = 1u;
    body[42] = 1u;
    memcpy(body + 22u, "NEW", 3u);
    body[43u + 1u] = 9u;
    body[43u + 2u] = 1u;
    body[43u + 10u] = 5u;
    feed_body(LIVE_STATROW, body, sizeof body);
    check("the reusing row is in", done(request) &&
        backend->stat_results(backend->self, request, rows, RECOMP_LIVE_MAX_LEADER_ROWS) == 1u);
    check("nothing of the old row is left", strcmp(rows[0].gamertag, "NEW") == 0 && rows[0].stat_count == 1u &&
        rows[0].stats[0].id == 9u && rows[0].stats[0].value == 5 &&
        rows[0].stats[1].id == 0u && rows[0].stats[1].type == 0u && rows[0].stats[1].value == 0 &&
        rows[0].stats[2].id == 0u && rows[0].stats[2].value == 0);
    backend->release(backend->self, request);

    /* Two rows are due and the server sends row 1 and a row 5: row 0 never
       came, so the request does not finish with a hole in it. */
    captured_count = 0u;
    request = backend->leader_enumerate(backend->self, 1u, 0u, 0u, 5u);
    memset(body, 0, sizeof body);
    put32be(body, read32be(captured[0] + MATCH_ASKED));
    body[8] = 1u;
    body[9] = 2u;
    feed_body(LIVE_STATROW, body, sizeof body);
    body[8] = 5u;
    feed_body(LIVE_STATROW, body, sizeof body);
    uint32_t hresult = 0u;
    check("a row past the total does not complete the answer",
        backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_PENDING);
    backend->release(backend->self, request);

    /* Changing total mid-answer (row 3 of 5, then row 0 of 2) must not finish
       with an unpopulated hole at row 1. */
    captured_count = 0u;
    request = backend->leader_enumerate(backend->self, 1u, 0u, 0u, 5u);
    memset(body, 0, sizeof body);
    put32be(body, read32be(captured[0] + MATCH_ASKED));
    body[8] = 3u;
    body[9] = 5u;
    feed_body(LIVE_STATROW, body, sizeof body);
    body[8] = 0u;
    body[9] = 2u;
    feed_body(LIVE_STATROW, body, sizeof body);
    check("a shrunk total mid-answer does not complete with a hole",
        backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_PENDING);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

/* The proof registers an account with a matchmaker once. A NONCE that says
   "no account" from a matchmaker this account has logged on to is not
   believed: forged from the server's address, it would have the client hand
   over the proof, and with it the account. */
static void checkDowngradeGuard(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    const char *list = "live-servers-test.txt";
    uint32_t hresult = 0u;
    copy = *identity;
    copy.ed_xuid = 0u; /* the proof is the HMAC account's */
    snprintf(copy.servers, sizeof copy.servers, "%s", list);
    remove(list);

    /* The list names a server by its name, so one is needed, whole. */
    char long_name[300];
    memset(long_name, 'a', sizeof long_name - 1u);
    long_name[sizeof long_name - 1u] = '\0';
    check("an account with a list needs the server's name",
        recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL) == NULL &&
        recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "") == NULL);
    check("and the whole of it", recomp_live_client_attach(&copy, "PLAYER", transcript_digest, long_name) == NULL);

    /* No list yet: the account registers, and the server is then remembered. */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "Example.Test:47700");
    check("attach for the guard test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    RecompLiveRequest request = backend->logon(backend->self);
    check("a missing list holds no server", !recomp_live_identity_knows_server(&copy, "example.test:47700"));
    answer_logon(false, 0u, 0x0a010009u);
    check("an unremembered server is sent the proof", captured_count == 2u && captured[1][5] == LIVE_LOGON &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) == 0 && done(request));
    check("and is remembered in lowercase", serversHold(list, "example.test:47700\n"));
    backend->release(backend->self, request);

    /* Its heartbeat is a logon too, and the one a forger has every 5 s. */
    const unsigned before = forget_calls;
    captured_count = 0u;
    recomp_live_client_tick(6000u);
    check("the guarded heartbeat asks for a challenge", captured_count == 2u && captured[0][5] == LIVE_CHALLENGE);
    answer_challenge(false);
    recomp_live_client_tick(6500u);
    check("a heartbeat withholds the proof", captured_kind(LIVE_LOGON) == 0u);
    check("and signs the account out", forget_calls == before + 1u && local_ina == 0u);
    recomp_live_client_detach();

    /* The next run reads the list: the game's own logon fails as a refused one does. */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_challenge(false);
    recomp_live_client_tick(1500u);
    check("a remembered server is not sent the proof", captured_count == 1u && captured_kind(LIVE_LOGON) == 0u);
    check("and that logon fails", backend->poll(backend->self, request, &hresult) == RECOMP_LIVE_FAILED &&
        hresult == 0x80070005u && local_ina == 0u);
    backend->release(backend->self, request);
    /* The account it does have still logs on there, with the key. */
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(true, 0u, 0x0a010009u);
    check("a remembered server still logs the account on", captured_count == 2u && captured[1][5] == LIVE_LOGON &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) != 0 && done(request));
    check("and is listed once", serversHold(list, "example.test:47700\n"));
    backend->release(backend->self, request);
    recomp_live_client_detach();

    /* Another matchmaker is not in the list, so it registers and joins it. */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "other.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010009u);
    check("another server is sent the proof", captured_count == 2u &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) == 0 && done(request));
    check("and joins the list", serversHold(list, "example.test:47700\nother.test:47700\n"));
    backend->release(backend->self, request);
    recomp_live_client_detach();

    /* An account the matchmaker already has logs on with its key, and that
       logon records the server too. */
    remove(list);
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(true, 0u, 0x0a010009u);
    check("an account that exists logs on without the proof", captured_count == 2u &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) != 0 && done(request));
    check("and records the server", serversHold(list, "example.test:47700\n"));
    backend->release(backend->self, request);
    recomp_live_client_detach();

    /* A list that is not one holds no server: the account registers, and the
       server's line goes after what was there. */
    static const char garbage[] = "\377\200\r\177 not a list";
    check("a garbage list is written", writeFile(list, (const uint8_t *)garbage, sizeof garbage)); /* its NUL too */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010009u);
    check("a garbage list holds no server", captured_count == 2u &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) == 0 && done(request));
    check("and the server is remembered after it", recomp_live_identity_knows_server(&copy, "example.test:47700"));
    backend->release(backend->self, request);
    recomp_live_client_detach();
    remove(list);

    /* A list that cannot be written still guards the run that logged on. */
    snprintf(copy.servers, sizeof copy.servers, "%s", "no-such-folder/live-servers-test.txt");
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010009u);
    check("a list that cannot be written still registers", done(request) &&
        !recomp_live_identity_knows_server(&copy, "example.test:47700"));
    backend->release(backend->self, request);
    captured_count = 0u;
    recomp_live_client_tick(6000u);
    answer_challenge(false);
    recomp_live_client_tick(6500u);
    check("and its run still withholds the proof", captured_kind(LIVE_LOGON) == 0u);
    recomp_live_client_detach();

    /* A list that is there but cannot be read may name the server. A folder
       is one on every platform: it does not open, or opens and does not read. */
    snprintf(copy.servers, sizeof copy.servers, "%s", ".");
    check("an unreadable list knows every server", recomp_live_identity_knows_server(&copy, "example.test:47700"));
    check("and is not written over", !recomp_live_identity_remember_server(&copy, "example.test:47700"));
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_challenge(false);
    recomp_live_client_tick(1500u);
    check("an unreadable list withholds the proof", captured_count == 1u && captured_kind(LIVE_LOGON) == 0u);
    backend->release(backend->self, request);
    recomp_live_client_detach();
}

/* "host:port <the key in hex>\n", as a pin is written. */
static void pin_line(char *out, size_t capacity, const char *server, const uint8_t seed[RECOMP_ED25519_SEED_BYTES])
{
    uint8_t key[RECOMP_ED25519_KEY_BYTES];
    recomp_ed25519_public_key(seed, key);
    int at = snprintf(out, capacity, "%s ", server);
    for (unsigned i = 0u; i < sizeof key && at > 0 && (size_t)at < capacity; ++i)
        at += snprintf(out + at, capacity - (size_t)at, "%02x", key[i]);
    if (at > 0 && (size_t)at + 1u < capacity) snprintf(out + at, capacity - (size_t)at, "\n");
}

/* The LOGGED a matchmaker answers request id with. */
static void feed_logged(uint32_t id, uint32_t hresult, uint32_t virtual_ina)
{
    uint8_t logged[28] = {0u};
    put32be(logged, id);
    put32be(logged + 4u, hresult);
    put32be(logged + 8u, virtual_ina);
    feed_body(LIVE_LOGGED, logged, sizeof logged);
}

/* The Ed25519 logon: the ED_LOGON carries the public key and a signature of
   the nonce and every other field, and registering sends nothing more. The
   server's key is pinned once it logs the account on, and an answer under
   another key, or with a bad signature, is dropped. The heartbeat is then one
   HEARTBEAT, and a refused one logs on afresh before anything signs the
   account out. A server that never answers gets the HMAC logon, unless its key
   is pinned. */
static void checkEdLogon(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    const char *list = "live-pins-test.txt";
    uint8_t other_seed[RECOMP_ED25519_SEED_BYTES], body[125];
    char pinned[160];
    memset(other_seed, 0x24, sizeof other_seed);
    copy = *identity;
    snprintf(copy.servers, sizeof copy.servers, "%s", list);
    remove(list);
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    check("attach for the Ed25519 test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    RecompLiveRequest request = backend->logon(backend->self);
    check("an Ed25519 logon asks for a signed challenge", request != 0u && captured_count == 1u &&
        captured[0][5] == LIVE_ED_CHALLENGE && captured_size[0] == MATCH_ASKED + 20u &&
        read64be(captured[0] + MATCH_ASKED + 4u) == copy.ed_xuid &&
        read64be(captured[0] + MATCH_ASKED + 12u) == copy.xuid);
    ed_nonce_body(body, false, server_seed);
    body[68] ^= 1u;
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("a nonce with a bad signature is dropped", captured_count == 1u);
    ed_nonce_for(body, 0u, 0x0009000012345678ull, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("a nonce naming another XUID is dropped", captured_count == 1u);
    ed_nonce_for(body, 2u, copy.ed_xuid, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("an upgrade nonce naming ed_xuid is dropped", captured_count == 1u);
    answer_challenge(false);
    check("an unsigned NONCE does not answer it", captured_count == 1u);
    ed_nonce_body(body, false, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("a signed nonce is answered", captured_count == 2u && captured[1][5] == LIVE_ED_LOGON &&
        captured_size[1] == MATCH_ASKED + 204u && read32be(captured[1] + MATCH_ASKED) == challenge_id() &&
        read64be(captured[1] + MATCH_ASKED + 4u) == copy.ed_xuid &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.ed_key, sizeof copy.ed_key) == 0);
    uint8_t message[16u + 1u + 44u + 96u];
    memset(message, 0x5a, 16u); /* the nonce */
    message[16] = LIVE_ED_LOGON;
    memcpy(message + 17u, captured[1] + MATCH_ASKED, 44u);        /* request, XUID, key */
    memcpy(message + 61u, captured[1] + MATCH_ASKED + 108u, 96u); /* everything after the signature */
    check("the ED_LOGON is signed with the account's key",
        recomp_ed25519_verify(copy.ed_key, message, sizeof message, captured[1] + MATCH_ASKED + 44u));
    feed_logged(read32be(captured[1] + MATCH_ASKED), 0u, 0x0a010009u);
    check("the Ed25519 logon is done", done(request) && local_ina == net_ina(0x0a010009u));
    RecompLiveUser user;
    check("the player is the Ed25519 account", backend->local_user(backend->self, &user) && user.xuid == copy.ed_xuid);
    /* Profile saves are keyed to the MAC, so it stays the HMAC XUID's (0.7.1's). */
    check("the MAC keeps the HMAC XUID's bytes", user.address.mac[0] == 0x00u && user.address.mac[1] == 0x50u &&
        user.address.mac[2] == 0xf2u && user.address.mac[3] == (uint8_t)copy.xuid &&
        user.address.mac[4] == (uint8_t)(copy.xuid >> 8) && user.address.mac[5] == (uint8_t)(copy.xuid >> 16));
    check("the former MAC is 0.7.2's, from the Ed25519 XUID", user.former_mac[0] == 0x00u &&
        user.former_mac[1] == 0x50u && user.former_mac[2] == 0xf2u && user.former_mac[3] == (uint8_t)copy.ed_xuid &&
        user.former_mac[4] == (uint8_t)(copy.ed_xuid >> 8) && user.former_mac[5] == (uint8_t)(copy.ed_xuid >> 16));
    pin_line(pinned, sizeof pinned, "example.test:47700", server_seed);
    check("the server's key is pinned", serversHold(list, pinned));
    backend->release(backend->self, request);

    /* The heartbeat is one HEARTBEAT, and MEMBERS with it. */
    captured_count = 0u;
    recomp_live_client_tick(6000u);
    check("an Ed25519 heartbeat is one HEARTBEAT", captured_count == 2u && captured[0][5] == LIVE_HEARTBEAT &&
        captured_size[0] == MATCH_ASKED + 24u && read64be(captured[0] + MATCH_ASKED + 4u) == copy.ed_xuid &&
        captured[1][5] == LIVE_MEMBERS);
    answer_logon(true, 0u, 0x0a01000au);
    check("its answer is adopted", local_ina == net_ina(0x0a01000au) && captured_count == 2u);

    /* A refused heartbeat logs on afresh, and does not sign the account out. */
    const unsigned before = forget_calls;
    captured_count = 0u;
    recomp_live_client_tick(11000u);
    feed_logged(read32be(captured[0] + MATCH_ASKED), 0x80070005u, 0u);
    check("a refused heartbeat logs on afresh", captured_count == 3u && captured[2][5] == LIVE_ED_CHALLENGE &&
        forget_calls == before && local_ina == net_ina(0x0a01000au));
    ed_nonce_body(body, true, other_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("a nonce under another key is dropped", captured_kind(LIVE_ED_LOGON) == 0u);
    answer_logon(true, 0u, 0x0a01000au);
    check("the pinned key logs the account on again", captured_kind(LIVE_ED_LOGON) == 1u &&
        forget_calls == before && local_ina == net_ina(0x0a01000au));
    /* A refused fresh logon signs it out. */
    captured_count = 0u;
    recomp_live_client_tick(16000u);
    answer_logon(true, 0x80070005u, 0u); /* the HEARTBEAT */
    answer_logon(true, 0x80070005u, 0u); /* and the logon it starts */
    check("a refused fresh logon signs the account out", forget_calls == before + 1u && local_ina == 0u);
    recomp_live_client_detach();

    /* A heartbeat-triggered fresh logon that times out (e.g. pinned key mismatch
       dropping every ED_NONCE) also signs the account out instead of looping. */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    answer_logon(true, 0u, 0x0a01000au);
    backend->release(backend->self, request);
    const unsigned before_to = forget_calls;
    captured_count = 0u;
    recomp_live_client_tick(6000u); /* HEARTBEAT */
    feed_logged(read32be(captured[0] + MATCH_ASKED), 0x80070005u, 0u);
    ed_nonce_body(body, true, other_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body); /* dropped: wrong key */
    recomp_live_client_tick(11100u); /* past LIVE_TIMEOUT_MS */
    check("a timed-out relogon after heartbeat refusal signs out", forget_calls == before_to + 1u && local_ina == 0u);
    recomp_live_client_detach();

    /* An unreadable server list refuses Ed25519 answers rather than trusting any key. */
    copy = *identity;
    snprintf(copy.servers, sizeof copy.servers, "%s", ".");
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    ed_nonce_body(body, false, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("an unreadable server list refuses ED_NONCE", captured_kind(LIVE_ED_LOGON) == 0u);
    backend->release(backend->self, request);
    recomp_live_client_detach();
    copy = *identity;
    snprintf(copy.servers, sizeof copy.servers, "%s", list);

    /* The next run reads the pin: a silent server keeps getting ED_CHALLENGE,
       and an answer under another key is refused there too. */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    recomp_live_client_tick(1500u);
    recomp_live_client_tick(2000u);
    recomp_live_client_tick(2500u);
    check("a pinned server is never sent the HMAC logon", captured_count == 4u &&
        captured_kind(LIVE_ED_CHALLENGE) == 4u);
    ed_nonce_body(body, true, other_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("and an answer under another key is refused", captured_kind(LIVE_ED_LOGON) == 0u);
    answer_logon(true, 0u, 0x0a010009u);
    check("the pinned key still logs on", done(request) && serversHold(list, pinned));
    backend->release(backend->self, request);
    recomp_live_client_detach();
    remove(list);

    /* A server that predates ED_CHALLENGE drops it: 2.5 s on (after five
       sends), the HMAC logon goes instead, with the HMAC account's XUID, and
       so do its heartbeats. */
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    recomp_live_client_tick(1500u);
    recomp_live_client_tick(2000u);
    recomp_live_client_tick(2500u);
    recomp_live_client_tick(3000u);
    check("an unanswered ED_CHALLENGE retries for 2.5 s", captured_count == 5u && captured_kind(LIVE_ED_CHALLENGE) == 5u);
    recomp_live_client_tick(3500u);
    check("then the HMAC logon goes", captured_count == 6u && captured[5][5] == LIVE_CHALLENGE &&
        captured_size[5] == MATCH_ASKED + 12u &&
        read32be(captured[5] + MATCH_ASKED) == read32be(captured[0] + MATCH_ASKED) &&
        read64be(captured[5] + MATCH_ASKED + 4u) == copy.xuid);
    answer_logon(false, 0u, 0x0a010009u);
    check("and registers with the proof", captured[6][5] == LIVE_LOGON &&
        memcmp(captured[6] + MATCH_ASKED + 12u, copy.proof, sizeof copy.proof) == 0 && done(request));
    check("as the HMAC account", backend->local_user(backend->self, &user) && user.xuid == copy.xuid);
    backend->release(backend->self, request);
    captured_count = 0u;
    recomp_live_client_tick(8500u);
    check("whose heartbeat is a logon", captured_count == 2u && captured[0][5] == LIVE_CHALLENGE);
    recomp_live_client_detach();

    /* Once fallback CHALLENGE is sent, a late ED_NONCE is ignored so the server's
       replaced challenge does not strand the working HMAC fallback logon. */
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    ed_nonce_body(body, false, server_seed); /* signed for the ED_CHALLENGE's id and ed_xuid */
    recomp_live_client_tick(3500u); /* triggers fallback to LIVE_CHALLENGE */
    check("fallback sent CHALLENGE", captured_count == 2u && captured[1][5] == LIVE_CHALLENGE);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("a late ED_NONCE after fallback is ignored", captured_count == 2u && captured_kind(LIVE_ED_LOGON) == 0u);
    answer_logon(false, 0u, 0x0a01000bu);
    check("so the fallback HMAC logon completes", done(request) &&
        backend->local_user(backend->self, &user) && user.xuid == copy.xuid);
    backend->release(backend->self, request);
    recomp_live_client_detach();

    /* One-time in-place upgrade of an existing HMAC account: ED_NONCE with
       status 2 and legacy XUID elicits ED_UPGRADE (carrying both the old key's
       HMAC and the new Ed25519 signature), keeps the legacy XUID and pins the
       server key; a subsequent logon uses normal ED_LOGON under that XUID. */
    copy = *identity;
    snprintf(copy.servers, sizeof copy.servers, "%s", list);
    remove(list);
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    ed_nonce_for(body, 2u, copy.xuid, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("status 2 sends ED_UPGRADE", captured_count == 2u && captured[1][5] == LIVE_ED_UPGRADE &&
        captured_size[1] == MATCH_ASKED + 236u &&
        read64be(captured[1] + MATCH_ASKED + 4u) == copy.xuid &&
        memcmp(captured[1] + MATCH_ASKED + 12u, copy.ed_key, sizeof copy.ed_key) == 0);
    uint8_t server_pub[RECOMP_ED25519_KEY_BYTES], hmac_msg[16u + 32u + 1u + 44u + 96u], want_mac[32u];
    uint8_t sig_msg[16u + 32u + 1u + 44u + 128u];
    recomp_ed25519_public_key(server_seed, server_pub);
    memset(hmac_msg, 0x5a, 16u);
    memcpy(hmac_msg + 16u, server_pub, 32u);
    hmac_msg[48] = LIVE_ED_UPGRADE;
    memcpy(hmac_msg + 49u, captured[1] + MATCH_ASKED, 44u);
    memcpy(hmac_msg + 93u, captured[1] + MATCH_ASKED + 140u, 96u);
    check("ED_UPGRADE carries the old key's HMAC",
        recomp_live_hmac(copy.key, hmac_msg, sizeof hmac_msg, want_mac) &&
        memcmp(want_mac, captured[1] + MATCH_ASKED + 108u, 32u) == 0);
    memset(sig_msg, 0x5a, 16u);
    memcpy(sig_msg + 16u, server_pub, 32u);
    sig_msg[48] = LIVE_ED_UPGRADE;
    memcpy(sig_msg + 49u, captured[1] + MATCH_ASKED, 44u);
    memcpy(sig_msg + 93u, captured[1] + MATCH_ASKED + 108u, 128u);
    check("ED_UPGRADE is signed with the Ed25519 key",
        recomp_ed25519_verify(copy.ed_key, sig_msg, sizeof sig_msg, captured[1] + MATCH_ASKED + 44u));
    feed_logged(read32be(captured[1] + MATCH_ASKED), 0u, 0x0a01000cu);
    check("upgraded logon keeps the legacy XUID and pins the server", done(request) &&
        backend->local_user(backend->self, &user) && user.xuid == copy.xuid &&
        user.address.mac[3] == (uint8_t)copy.xuid && serversHold(list, pinned));
    backend->release(backend->self, request);
    captured_count = 0u;
    recomp_live_client_tick(6000u);
    check("upgraded heartbeat uses the legacy XUID", captured_count == 2u && captured[0][5] == LIVE_HEARTBEAT &&
        read64be(captured[0] + MATCH_ASKED + 4u) == copy.xuid);
    recomp_live_client_detach();

    /* After upgrading, the next run receives status 1 with the legacy XUID and
       sends a normal ED_LOGON (no HMAC). */
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, "example.test:47700");
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    request = backend->logon(backend->self);
    ed_nonce_for(body, 1u, copy.xuid, server_seed);
    feed_body(LIVE_ED_NONCE, body, sizeof body);
    check("an already-upgraded account sends ED_LOGON with legacy XUID", captured_count == 2u &&
        captured[1][5] == LIVE_ED_LOGON && read64be(captured[1] + MATCH_ASKED + 4u) == copy.xuid);
    feed_logged(read32be(captured[1] + MATCH_ASKED), 0u, 0x0a01000du);
    check("and stays on the legacy XUID", done(request) &&
        backend->local_user(backend->self, &user) && user.xuid == copy.xuid);
    backend->release(backend->self, request);
    recomp_live_client_detach();
    remove(list);
}

static void checkIdentityFile(void)
{
    const char *path = "live-identity-test.bin";
    remove(path);
#ifdef _WIN32
    _putenv_s("RECOMP_LIVE_IDENTITY", path);
#else
    setenv("RECOMP_LIVE_IDENTITY", path, 1);
#endif
    RecompLiveIdentity first, second;
    /* A list the account before this one left: the new account has logged on nowhere. */
    const char *list = "live-identity-test.bin.servers.txt";
    check("a stale server list is written", writeFile(list, (const uint8_t *)"example.test:47700\n", 19u));
    check("a first load makes a secret", recomp_live_identity_load(NULL, &first) && first.xuid != 0u);
    check("the server list is beside the identity", strcmp(first.servers, list) == 0);
    check("a new secret drops the old server list", !recomp_live_identity_knows_server(&first, "example.test:47700"));
    check("an account remembers a server", recomp_live_identity_remember_server(&first, "example.test:47700"));
    check("the secret is kept", recomp_live_identity_load(NULL, &second) &&
        memcmp(first.secret, second.secret, sizeof first.secret) == 0 && first.xuid == second.xuid);
    check("and so is its server list", recomp_live_identity_knows_server(&second, "example.test:47700"));
    remove(list);
    uint8_t short_file[31] = {0u};
    check("a short file is written", writeFile(path, short_file, sizeof short_file));
    check("a damaged file is refused", !recomp_live_identity_load(NULL, &second));
    remove(path);
#ifdef _WIN32
    _putenv_s("RECOMP_LIVE_IDENTITY", "");
#else
    unsetenv("RECOMP_LIVE_IDENTITY");
#endif
}

/* The in-memory backend (live_backend_local.c) stands in for the matchmaker, so
   its leader pages and session slots must behave as tools/matchmaker.py's do. */
static void checkLocalBackend(void)
{
    const RecompLiveBackend *local = recomp_live_backend_local();
    check("the local backend exists", local != NULL);
    if (local == NULL) return;
    recomp_live_backend_set(local);
    check("the local backend installs", recomp_live_backend() == local);
    recomp_live_backend_local_reset();

    /* Board 1 seeds 25, 18, 10 and 4 wins: four rows, highest first. */
    RecompLiveLeaderRow rows[8];
    RecompLiveRequest request = local->leader_enumerate(local->self, 1u, 0u, 0u, 2u);
    check("the local page keeps to count", request != 0u &&
        local->stat_results(local->self, request, rows, 8u) == 2u &&
        rows[0].rank == 1u && rows[1].rank == 2u &&
        local->leader_total(local->self, request) == 4u);
    local->release(local->self, request);

    /* A pivot ("around me") starts the page at that player's rank, not rank 1. */
    request = local->leader_enumerate(local->self, 1u, 0x0009000000a1b2c4ull, 1u, 2u); /* Bob, rank 2 */
    check("the local pivot page starts at its rank", request != 0u &&
        local->stat_results(local->self, request, rows, 8u) == 2u &&
        rows[0].xuid == 0x0009000000a1b2c4ull && rows[0].rank == 2u && rows[1].rank == 3u);
    local->release(local->self, request);

    /* A board ranks by the rating stat (-2) first, then by the lowest stat id
       for rows without one, as board_tally() in tools/matchmaker.py does. */
    const uint64_t ann = 0x0009000000a1b2c3ull, bob = 0x0009000000a1b2c4ull, cara = 0x0009000000a1b2c5ull;
    const RecompLiveStat ann_stats[2] = {{1u, 2u, 100}, {0xfffeu, 2u, 5}};
    const RecompLiveStat bob_stats[1] = {{1u, 2u, 1000}};
    const RecompLiveStat cara_stats[1] = {{0xfffeu, 2u, 9}};
    local->release(local->self, local->stat_write(local->self, 3u, ann, ann_stats, 2u));
    local->release(local->self, local->stat_write(local->self, 3u, bob, bob_stats, 1u));
    local->release(local->self, local->stat_write(local->self, 3u, cara, cara_stats, 1u));
    request = local->leader_enumerate(local->self, 3u, 0u, 1u, 3u);
    check("the local board ranks by the rating, unrated rows last", request != 0u &&
        local->stat_results(local->self, request, rows, 8u) == 3u &&
        rows[0].xuid == cara && rows[1].xuid == ann && rows[2].xuid == bob);
    local->release(local->self, request);

    /* An empty write changes nothing and takes no row. */
    uint32_t hresult = 1u;
    request = local->stat_write(local->self, 5u, ann, ann_stats, 0u);
    check("an empty local stat write succeeds", request != 0u &&
        local->poll(local->self, request, &hresult) == RECOMP_LIVE_DONE && hresult == 0u);
    local->release(local->self, request);
    request = local->leader_enumerate(local->self, 5u, 0u, 1u, 3u);
    check("an empty local stat write makes no row", request != 0u &&
        local->leader_total(local->self, request) == 0u);
    local->release(local->self, request);

    /* A player with no row reads as a row with no stats and rank 0. */
    const uint64_t asked[2] = {ann, 0x1234ull};
    request = local->stat_read(local->self, 5u, asked, 2u);
    check("a missing xuid reads as an empty row", request != 0u &&
        local->stat_results(local->self, request, rows, 8u) == 2u &&
        rows[0].xuid == ann && rows[0].stat_count == 0u && rows[0].rank == 0u &&
        rows[1].xuid == 0x1234ull && rows[1].stat_count == 0u && rows[1].rank == 0u);
    local->release(local->self, request);

    /* A full request table refuses a create without using up a session slot:
       two of the eight slots hold the seed, so six creates still fit. */
    RecompLiveRequest filled[64];
    unsigned filled_count = 0u;
    while (filled_count < 64u) {
        const RecompLiveRequest spent = local->search(local->self, 1u, NULL, 0u);
        if (spent == 0u) break;
        filled[filled_count++] = spent;
    }
    check("the local request table is bounded", filled_count < 64u);
    const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS] = {1u, 1u, 0u, 0u};
    check("a full request table refuses the session",
        local->session_create(local->self, slots, NULL, 0u) == 0u);
    for (unsigned i = 0u; i < filled_count; ++i) local->release(local->self, filled[i]);
    unsigned created = 0u;
    for (; created < 8u; ++created) {
        const RecompLiveRequest made = local->session_create(local->self, slots, NULL, 0u);
        uint32_t hresult = 0u;
        if (made == 0u || local->poll(local->self, made, &hresult) != RECOMP_LIVE_DONE) break;
    }
    check("the refused create kept its session slot", created == 6u);

    recomp_live_backend_set(NULL);
}

static char *readFile(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) return NULL;
    fseek(file, 0, SEEK_END);
    const long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length <= 0) {
        fclose(file);
        return NULL;
    }
    char *text = (char *)malloc((size_t)length + 1u);
    if (text == NULL || fread(text, 1, (size_t)length, file) != (size_t)length) {
        free(text);
        fclose(file);
        return NULL;
    }
    text[length] = '\0';
    fclose(file);
    *size = (size_t)length;
    return text;
}

static uint8_t chat_got_kid[8];
static uint64_t chat_got_xuid;
static char chat_got_tag[RECOMP_LIVE_GAMERTAG_BYTES];
static char chat_got_text[RECOMP_LIVE_CHAT_MAX_BYTES + 1];
static unsigned chat_got_count;

static void on_test_chat(const uint8_t kid[8], uint64_t xuid, const char *gamertag, const char *text)
{
    memcpy(chat_got_kid, kid, 8u);
    chat_got_xuid = xuid;
    strncpy(chat_got_tag, gamertag, sizeof chat_got_tag - 1u);
    chat_got_tag[sizeof chat_got_tag - 1u] = '\0';
    strncpy(chat_got_text, text, sizeof chat_got_text - 1u);
    chat_got_text[sizeof chat_got_text - 1u] = '\0';
    ++chat_got_count;
}

static void checkChat(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    uint8_t kid[8];
    memcpy(kid, "CHATKID1", 8u);
    copy = *identity;
    chat_got_count = 0u;
    recomp_live_client_set_chat_handler(on_test_chat);
    backend = recomp_live_client_attach(&copy, "PLAYER", transcript_digest, NULL);
    check("attach for chat test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest logon = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010011u);
    check("chat test logs on", done(logon));
    backend->release(backend->self, logon);

    uint8_t got_kid[8] = {0};
    check("not in session yet", !recomp_live_client_session_kid(got_kid));
    backend->presence(backend->self, 0x13u, kid);
    check("session kid reported", recomp_live_client_session_kid(got_kid) && memcmp(got_kid, kid, 8u) == 0);

    captured_count = 0u;
    check("send chat queues LIVE_CHAT", recomp_live_client_send_chat(kid, "gg wp!") &&
        captured_count == 1u && captured[0][5] == LIVE_CHAT &&
        memcmp(captured[0] + MATCH_ASKED + 4u, kid, 8u) == 0 &&
        captured[0][MATCH_ASKED + 12u] == 6u &&
        memcmp(captured[0] + MATCH_ASKED + 13u, "gg wp!", 6u) == 0);
    uint8_t done_body[8];
    put32be(done_body, read32be(captured[0] + MATCH_ASKED));
    put32be(done_body + 4u, 0u);
    feed_body(LIVE_DONE, done_body, sizeof done_body);

    uint8_t msg[33u + 10u];
    memset(msg, 0, sizeof msg);
    memcpy(msg, kid, 8u);
    msg[15] = 0x2au;
    memcpy(msg + 16u, "Hayabusa", 8u);
    msg[32] = 10u;
    memcpy(msg + 33u, "nice match", 10u);
    feed_body(LIVE_CHAT_MSG, msg, sizeof msg);
    check("LIVE_CHAT_MSG delivered to handler",
        chat_got_count == 1u && chat_got_xuid == 0x2au &&
        memcmp(chat_got_kid, kid, 8u) == 0 &&
        strcmp(chat_got_tag, "Hayabusa") == 0 &&
        strcmp(chat_got_text, "nice match") == 0);

    recomp_live_client_set_chat_handler(NULL);
    recomp_live_client_detach();
}

static RecompLiveTvState tv_got_state;
static unsigned tv_state_calls;
static RecompLiveTvFrame tv_got_frame;
static unsigned tv_frame_calls;
static RecompLiveTvNotify tv_got_notify;
static unsigned tv_notify_calls;

static void on_tv_state(const RecompLiveTvState *st, void *user)
{
    (void)user;
    tv_got_state = *st;
    ++tv_state_calls;
}

static void on_tv_frame(const RecompLiveTvFrame *fr, void *user)
{
    (void)user;
    tv_got_frame = *fr;
    ++tv_frame_calls;
}

static void on_tv_notify(const RecompLiveTvNotify *nt, void *user)
{
    (void)user;
    tv_got_notify = *nt;
    ++tv_notify_calls;
}

static void checkTvProtocol(const RecompLiveIdentity *identity)
{
    static RecompLiveIdentity copy;
    copy = *identity;
    backend = recomp_live_client_attach(&copy, "KASUMI", transcript_digest, NULL);
    check("attach for DOA TV test", backend != NULL);
    recomp_live_client_tick(1000u);
    captured_count = 0u;
    const RecompLiveRequest logon = backend->logon(backend->self);
    answer_logon(false, 0u, 0x0a010005u);
    check("DOA TV logon completes", done(logon));
    backend->release(backend->self, logon);

    tv_state_calls = tv_frame_calls = tv_notify_calls = 0u;
    const RecompLiveTvCallbacks cbs = {on_tv_state, on_tv_frame, on_tv_notify, NULL};
    backend->tv_set_callbacks(backend->self, &cbs);

    /* TV_LIST + TV_ROW */
    captured_count = 0u;
    const RecompLiveRequest list_req = backend->tv_list(backend->self);
    check("tv_list sends LIVE_TV_LIST", captured_count == 1u && captured[0][5] == LIVE_TV_LIST);
    const uint32_t list_id = read32be(captured[0] + MATCH_ASKED);
    uint8_t row_body[116u + 4u];
    memset(row_body, 0, sizeof row_body);
    put32be(row_body, list_id);
    row_body[8] = 0u;
    row_body[9] = 1u;
    const uint8_t kid[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    memcpy(row_body + 10u, kid, 8u);
    memcpy(row_body + 10u + 32u, "AYANE", 5u);
    row_body[10u + 68u] = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    row_body[10u + 69u] = 3u;
    row_body[10u + 70u] = 16u;
    row_body[10u + 71u] = 1u;
    memcpy(row_body + 10u + 72u, "AYANE", 5u);
    memcpy(row_body + 10u + 88u, "HAYATE", 6u);
    row_body[10u + 105u] = 4u; /* attr_len = 4 */
    feed_body(LIVE_TV_ROW, row_body, sizeof row_body);
    RecompLiveTvRow rows[2];
    check("tv_list finishes and parses row", done(list_req) &&
        backend->tv_rows(backend->self, list_req, rows, 2u) == 1u &&
        memcmp(rows[0].session.id.kid, kid, 8u) == 0 &&
        rows[0].flags == RECOMP_LIVE_TV_FLAG_IN_FIGHT &&
        rows[0].spectator_count == 3u && rows[0].spectator_max == 16u &&
        strcmp(rows[0].fighter0, "AYANE") == 0 && strcmp(rows[0].fighter1, "HAYATE") == 0 &&
        !rows[0].has_score);
    backend->release(backend->self, list_req);

    /* A matchmaker with TV_SCORE adds the host's scoreboard after the attributes. */
    captured_count = 0u;
    const RecompLiveRequest score_list = backend->tv_list(backend->self);
    uint8_t score_row[sizeof row_body + 11u];
    memcpy(score_row, row_body, sizeof row_body);
    put32be(score_row, read32be(captured[0] + MATCH_ASKED));
    static const uint8_t tail[11] = {45u, 5u, 0u, 120u, 0u, 240u, 13u, 255u, 246u, 0u, 240u}; /* life -10 is 255, 246 */
    memcpy(score_row + sizeof row_body, tail, sizeof tail);
    feed_body(LIVE_TV_ROW, score_row, sizeof score_row);
    check("TV_ROW scoreboard parses", done(score_list) &&
        backend->tv_rows(backend->self, score_list, rows, 2u) == 1u && rows[0].has_score &&
        rows[0].score.timer == 45u && rows[0].score.character[0] == 5u && rows[0].score.life[0] == 120 &&
        rows[0].score.max_life[0] == 240u && rows[0].score.character[1] == 13u &&
        rows[0].score.life[1] == -10 && rows[0].score.max_life[1] == 240u);
    backend->release(backend->self, score_list);

    /* TV_WATCH + TV_STATUS */
    captured_count = 0u;
    const RecompLiveRequest w_req = backend->tv_watch(backend->self, kid, RECOMP_LIVE_TV_ACTION_WATCH);
    check("tv_watch sends LIVE_TV_WATCH", captured_count == 1u && captured[0][5] == LIVE_TV_WATCH);
    uint8_t st_body[21];
    memset(st_body, 0, sizeof st_body);
    put32be(st_body, read32be(captured[0] + MATCH_ASKED));
    memcpy(st_body + 8u, kid, 8u);
    st_body[16] = 4u;
    st_body[17] = 16u;
    st_body[18] = 2u;
    st_body[19] = 9u;
    st_body[20] = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    feed_body(LIVE_TV_STATUS, st_body, sizeof st_body);
    RecompLiveTvStatus status;
    check("tv_watch parses TV_STATUS", done(w_req) && backend->tv_status(backend->self, w_req, &status) &&
        status.spectator_count == 4u && status.waitlist_pos == 2u && status.offer_seconds == 9u);
    backend->release(backend->self, w_req);

    /* TV_LOBBY_STATE + TV_PUBLISH outbound */
    captured_count = 0u;
    RecompLiveTvState out_st;
    memset(&out_st, 0, sizeof out_st);
    memcpy(out_st.kid, kid, 8u);
    out_st.flags = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    out_st.player_count = 1u;
    out_st.players[0].xuid = 0x123456789abcdef0ull;
    snprintf(out_st.players[0].gamertag, sizeof out_st.players[0].gamertag, "KASUMI");
    backend->tv_lobby_state(backend->self, &out_st);
    const uint8_t sample[4] = {'T', 'V', '0', '1'};
    backend->tv_publish(backend->self, kid, RECOMP_LIVE_TV_STREAM_FRAME, sample, sizeof sample);
    check("tv_lobby_state and tv_publish send expected kinds",
        captured_count == 2u && captured[0][5] == LIVE_TV_LOBBY_STATE && captured[1][5] == LIVE_TV_PUBLISH);
    const RecompLiveTvScore out_score = {45u, {5u, 13u}, {120, -10}, {240u, 240u}};
    backend->tv_score(backend->self, kid, &out_score);
    check("tv_score sends kid and the row's scoreboard bytes",
        captured_count == 3u && captured[2][5] == LIVE_TV_SCORE && captured_size[2] == MATCH_ASKED + 4u + 8u + 11u &&
        memcmp(captured[2] + MATCH_ASKED + 4u, kid, 8u) == 0 &&
        memcmp(captured[2] + MATCH_ASKED + 12u, tail, sizeof tail) == 0);

    /* TV_STATE, TV_FRAME, TV_NOTIFY inbound pushes */
    uint8_t state_pkt[32u + 2u + 29u];
    memset(state_pkt, 0, sizeof state_pkt);
    memcpy(state_pkt, kid, 8u);
    state_pkt[8] = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    state_pkt[9] = 5u;
    state_pkt[12] = 3u; /* public_open = 3 */
    state_pkt[30] = 2u; /* settings_len = 2 */
    state_pkt[31] = 1u; /* player_count = 1 */
    memcpy(state_pkt + 32u + 2u + 12u, "RYU", 3u);
    feed_body(LIVE_TV_STATE, state_pkt, sizeof state_pkt);
    check("TV_STATE callback fires", tv_state_calls == 1u && tv_got_state.spectator_count == 5u &&
        tv_got_state.public_open == 3u && tv_got_state.player_count == 1u &&
        strcmp(tv_got_state.players[0].gamertag, "RYU") == 0);

    uint8_t frame_pkt[12u + 4u];
    memset(frame_pkt, 0, sizeof frame_pkt);
    memcpy(frame_pkt, kid, 8u);
    frame_pkt[8] = RECOMP_LIVE_TV_STREAM_FRAME;
    frame_pkt[9] = RECOMP_LIVE_TV_FRAME_FIRST;
    frame_pkt[11] = 4u;
    memcpy(frame_pkt + 12u, sample, 4u);
    feed_body(LIVE_TV_FRAME, frame_pkt, sizeof frame_pkt);
    check("TV_FRAME callback fires", tv_frame_calls == 1u && tv_got_frame.flags == RECOMP_LIVE_TV_FRAME_FIRST &&
        tv_got_frame.size == 4u && memcmp(tv_got_frame.data, sample, 4u) == 0);

    uint8_t notify_pkt[19];
    memset(notify_pkt, 0, sizeof notify_pkt);
    memcpy(notify_pkt, kid, 8u);
    notify_pkt[8] = RECOMP_LIVE_TV_EVENT_SLOT_OFFER;
    notify_pkt[9] = 10u;
    notify_pkt[10] = 1u;
    feed_body(LIVE_TV_NOTIFY, notify_pkt, sizeof notify_pkt);
    check("TV_NOTIFY callback fires", tv_notify_calls == 1u &&
        tv_got_notify.event == RECOMP_LIVE_TV_EVENT_SLOT_OFFER && tv_got_notify.value == 10u);

    /* Short 8-byte failing TV_STATUS completes immediately with the server HRESULT. */
    captured_count = 0u;
    const RecompLiveRequest watch_err = backend->tv_watch(backend->self, kid, RECOMP_LIVE_TV_ACTION_WATCH);
    check("TV_WATCH error request sent", watch_err != 0u && captured_count == 1u);
    uint8_t short_err[8];
    put32be(short_err, read32be(captured[0] + MATCH_ASKED));
    put32be(short_err + 4u, 0x80070057u);
    feed_body(LIVE_TV_STATUS, short_err, sizeof short_err);
    uint32_t err_hr = 0u;
    check("short TV_STATUS error finishes immediately",
        backend->poll(backend->self, watch_err, &err_hr) == RECOMP_LIVE_FAILED && err_hr == 0x80070057u);
    backend->release(backend->self, watch_err);

    /* Truncated 12-byte failing TV_STATUS (between 8 and 21 bytes) must be rejected. */
    uint8_t trunc_err[12];
    memset(trunc_err, 0, sizeof trunc_err);
    put32be(trunc_err, read32be(captured[0] + MATCH_ASKED));
    put32be(trunc_err + 4u, 0x80070057u);
    const RecompLiveRequest watch_trunc = backend->tv_watch(backend->self, kid, RECOMP_LIVE_TV_ACTION_WATCH);
    put32be(trunc_err, read32be(captured[captured_count - 1u] + MATCH_ASKED));
    feed_body(LIVE_TV_STATUS, trunc_err, sizeof trunc_err);
    check("truncated 12-byte TV_STATUS is ignored",
        backend->poll(backend->self, watch_trunc, &err_hr) == RECOMP_LIVE_PENDING);
    backend->release(backend->self, watch_trunc);

    /* A TV_STATUS carrying another request's ID (wrong kind) must not complete it. */
    captured_count = 0u;
    const RecompLiveRequest list_req2 = backend->tv_list(backend->self);
    check("TV_LIST for kind-guard test sent", list_req2 != 0u && captured_count == 1u);
    put32be(short_err, read32be(captured[0] + MATCH_ASKED));
    put32be(short_err + 4u, 0x80070057u);
    feed_body(LIVE_TV_STATUS, short_err, sizeof short_err);
    check("TV_STATUS ignored for LIVE_TV_LIST slot",
        backend->poll(backend->self, list_req2, &err_hr) == RECOMP_LIVE_PENDING);
    backend->release(backend->self, list_req2);

    /* Oversized TV_LOBBY_STATE must be rejected (never silently truncated). */
    RecompLiveTvState bad_st;
    memset(&bad_st, 0, sizeof bad_st);
    bad_st.player_count = RECOMP_LIVE_TV_MAX_PLAYERS + 1u;
    captured_count = 0u;
    backend->tv_lobby_state(backend->self, &bad_st);
    check("oversized TV_LOBBY_STATE is not sent", captured_count == 0u);

    /* Local backend: waitlist offer notify, expiry on tick, invalid action, leave status. */
    recomp_live_backend_local_reset();
    const RecompLiveBackend *lb = recomp_live_backend_local();
    tv_notify_calls = 0u;
    lb->tv_set_callbacks(lb->self, &cbs);
    uint32_t open_slots[RECOMP_LIVE_SESSION_SLOTS] = {1u, 1u, 0u, 0u};
    const RecompLiveRequest sc = lb->session_create(lb->self, open_slots, NULL, 0u);
    RecompLiveSessionId lsid;
    check("local session created for TV", lb->session_id(lb->self, sc, &lsid));
    lb->release(lb->self, sc);
    lb->tick(lb->self, 1000u);
    const RecompLiveRequest lw = lb->tv_watch(lb->self, lsid.kid, RECOMP_LIVE_TV_ACTION_WATCH);
    lb->release(lb->self, lw);
    const RecompLiveRequest lwl = lb->tv_watch(lb->self, lsid.kid, RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN);
    RecompLiveTvStatus lst;
    check("local waitlist join grants offer and emits SLOT_OFFER",
        lb->tv_status(lb->self, lwl, &lst) && lst.offer_seconds == 10u &&
        tv_notify_calls == 1u && tv_got_notify.event == RECOMP_LIVE_TV_EVENT_SLOT_OFFER);
    lb->release(lb->self, lwl);
    lb->tick(lb->self, 12000u);
    check("local waitlist offer expires on tick",
        tv_notify_calls == 2u && tv_got_notify.event == RECOMP_LIVE_TV_EVENT_OFFER_EXPIRED);
    const RecompLiveRequest lbad = lb->tv_watch(lb->self, lsid.kid, 99u);
    uint32_t bad_hr = 0u;
    check("local invalid TV action returns E_INVALIDARG",
        lb->poll(lb->self, lbad, &bad_hr) == RECOMP_LIVE_FAILED && bad_hr == 0x80070057u);
    lb->release(lb->self, lbad);
    const RecompLiveRequest llv = lb->tv_watch(lb->self, lsid.kid, RECOMP_LIVE_TV_ACTION_LEAVE);
    check("local leave populates kid and max",
        lb->tv_status(lb->self, llv, &lst) && memcmp(lst.kid, lsid.kid, 8u) == 0 && lst.spectator_max == 16u);
    lb->release(lb->self, llv);

    recomp_live_client_detach();
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : getenv("RECOMP_LIVE_VECTORS");
    size_t size = 0u;
    char *file = path != NULL ? readFile(path, &size) : NULL;
    if (file == NULL) {
        fprintf(stderr, "FAIL cannot read %s\n", path != NULL ? path : "tools/live_vectors.json");
        return 1;
    }
    document = file;
    check("the vectors are protocol 2", readNumber(document, "protocol", 0u) == 2u);
    const char *identity = findKey(document, "identity");
    if (identity == NULL) {
        fprintf(stderr, "FAIL the vectors carry no identity\n");
        return 1;
    }
    uint8_t secret[RECOMP_LIVE_IDENTITY_SECRET_BYTES] = {0u};
    check("the vectors carry a secret",
        readHex(findKey(identity, "secret"), secret, sizeof secret) == sizeof secret);
    RecompLiveIdentity mine;
    recomp_live_identity_from_secret(secret, &mine);
    check("the XUID comes from the secret", mine.xuid == readNumber(identity, "xuid", 0u));
    uint8_t proof[RECOMP_LIVE_IDENTITY_PROOF_BYTES];
    check("the proof comes from the secret",
        readHex(findKey(identity, "proof"), proof, sizeof proof) == sizeof proof &&
        memcmp(proof, mine.proof, sizeof proof) == 0);
    uint8_t key[RECOMP_LIVE_IDENTITY_KEY_BYTES];
    check("the key comes from the secret",
        readHex(findKey(identity, "key"), key, sizeof key) == sizeof key && memcmp(key, mine.key, sizeof key) == 0);
    uint8_t ed_seed[RECOMP_LIVE_ED_KEY_BYTES], ed_key[RECOMP_LIVE_ED_KEY_BYTES];
    check("the Ed25519 account comes from the secret",
        readHex(findKey(identity, "ed_seed"), ed_seed, sizeof ed_seed) == sizeof ed_seed &&
        memcmp(ed_seed, mine.ed_seed, sizeof ed_seed) == 0 &&
        readHex(findKey(identity, "ed_key"), ed_key, sizeof ed_key) == sizeof ed_key &&
        memcmp(ed_key, mine.ed_key, sizeof ed_key) == 0 && mine.ed_xuid == readNumber(identity, "ed_xuid", 0u));
    /* RFC 4231, test case 1: its 20-byte key, which HMAC pads with zeros as this one is. */
    uint8_t rfc_key[RECOMP_LIVE_IDENTITY_KEY_BYTES] = {0u}, rfc_mac[RECOMP_LIVE_HMAC_BYTES], mac[RECOMP_LIVE_HMAC_BYTES];
    memset(rfc_key, 0x0b, 20u);
    check("HMAC-SHA256 is RFC 4231's",
        readHex("\"b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7\"", rfc_mac, sizeof rfc_mac) ==
            sizeof rfc_mac &&
        recomp_live_hmac(rfc_key, (const uint8_t *)"Hi There", 8u, mac) && memcmp(mac, rfc_mac, sizeof mac) == 0);
    check("the vectors carry a nonce", readHex(findKey(document, "nonce"), test_nonce, sizeof test_nonce) == 8u);
    check("the vectors carry a digest",
        readString(document, "digest", transcript_digest, sizeof transcript_digest) == 64u);
    check("the vectors carry a gamertag", readString(document, "gamertag", transcript_tag, sizeof transcript_tag) != 0u);
    backend = recomp_live_client_attach(&mine, transcript_tag, transcript_digest, NULL);
    check("attach", backend != NULL);

    char object[16384]; /* a group-7 step carries a 61-stat request, answer and stats list */
    const char *cursor = findKey(document, "steps");
    uint64_t now = 0u;
    unsigned steps = 0u;
    while (cursor != NULL && nextStep(&cursor, object, sizeof object) != NULL) {
        Step step;
        parseStep(object, &step);
        now += 16u;
        recomp_live_client_tick(now);
        runStep(&step, now);
        ++steps;
    }
    check("every kind is in the vectors", steps == VECTOR_STEPS);

    checkRetriesAndTimeout(&mine);
    checkConnectRetry(&mine);
    checkHeartbeatRefused(&mine);
    checkCookie(&mine);
    checkPushSlots(&mine);
    checkPushAfterTimeout(&mine);
    checkHeartbeat(&mine);
    checkLanEndpoint(&mine);
    checkStatTypes(&mine);
    checkGroupChildren(&mine);
    checkInviteNeedsEverySlot(&mine);
    checkOverlappingFriends(&mine);
    checkLoggedTagLength(&mine);
    checkRowsAfterReuse(&mine);
    checkChat(&mine);
    checkDowngradeGuard(&mine);
    checkEdLogon(&mine);
    checkTvProtocol(&mine);
    checkIdentityFile();
    checkLocalBackend();

    recomp_live_client_detach();
    check("detach", server_handler == NULL);
    free(file);
    if (failures != 0) fprintf(stderr, "%d checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
