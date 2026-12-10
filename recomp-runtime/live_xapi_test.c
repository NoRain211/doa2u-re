/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_xapi.h"
#include "live_backend.h"
#include "live_session.h"
#include "live_transport.h"
#include "live_tv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Drives the guest XOnline thunks the way the game does: arguments are pushed
   at ESP and kernel_return's cleanup is checked, then the guest records the
   handlers wrote are read back. Guest memory is one flat array here, so the
   addresses below are the test's own choice except where the game's own
   globals are named (the profile's bound XUID). */

enum {
    STACK = 0x1000,
    USERS = 0x2000,
    USERS2 = 0x2200,
    ATTRIBUTES = 0x3000,
    WIDE_SOURCE = 0x3400,
    BLOB_SOURCE = 0x3500,
    SPECS = 0x3600,
    REQUEST = 0x4000,
    REQUEST2 = 0x4018,
    STAT_ENTRIES = 0x4100,
    STAT_ENTRIES2 = 0x4280,
    OUT = 0x5000,
    TASK_OUT = OUT + 0x20,
    KID_OUT = OUT + 0x30,
    KEY_OUT = OUT + 0x40,
    COUNT_OUT = OUT + 0x60,
    RESULT_ARRAY = OUT + 0x70,
    BOARD_OUT = OUT + 0x80,
    ROWS_OUT = OUT + 0x90,
    STATS_OUT = OUT + 0xa0,
    TAG_OUT = OUT + 0xb0,
    FRIEND_RECORD = 0x4400,
    FRIEND_XUID_LO = FRIEND_RECORD + 0x00,
    FRIEND_XUID_HI = FRIEND_RECORD + 0x04,
    MUTES = 0x4500,
    FRIENDS = 0x4600,
    /* Group 7: 63 entries of 16 bytes for the write and read records, and the
       62 requested ids of its leaderboard. */
    GROUP7_STATS = 0x4800,
    GROUP7_STAT_IDS = 0x4c00,
    /* The profile write and read: up to twelve records of 0x18 bytes, two stat
       entries each. */
    MULTI_RECORDS = 0x5a00,
    MULTI_ENTRIES = 0x5c00,
    LEADER_ROWS = 0x6a00,
    LEADER_STATS = 0x6b00,
    DEST = 0x6c00,
    GROUP7_LEADER_STATS = 0x7000, /* 62 row entries of 16 bytes */
    /* A whole stat upload: the game's own context holds 12 records, so the
       tests use boards 0x20.. for twelve, 0x30.. for a refused one, and a call
       of 17 records for one more than a task carries. */
    UPLOAD_BOARD = 0x20,
    REFUSE_BOARD = 0x30,
    UPLOAD_RECORDS = 0x7400, /* 17 records of 0x18 bytes */
    UPLOAD_ENTRIES = 0x7600, /* one 16-byte entry per record */
    /* XNetQosLookup's XNADDR *apxna[]: three pointers, then the XNADDRs. */
    QOS_XNADDRS = 0x7800,
    QOS_XNADDR_1 = 0x7900,
    QOS_XNADDR_2 = 0x7940,
    QOS_XNADDR_3 = 0x7980,
    GUEST_BYTES = 0x1000000, /* past g_session_players (0xf096f8) */
    HEAP_START = 0x600000,
    PROFILE_XUID = 0x007ef8e0u + 0xabe8u,
};

enum {
    TASK_RUNNING = 0u,
    TASK_SUCCESS = 0x001500f0u,
    TASK_RESULTS = 0x001500f1u,
    TASK_IDLE = 0x001500f2u,
    TASK_LOGON = 0x001510f0u,
    E_INVALIDARG = 0x80150005u,
    E_FAIL = 0x80004005u,
};

static const uint32_t thunk_get_users = 0x00393b96u;
static const uint32_t thunk_logon = 0x00393ba1u;
static const uint32_t thunk_logon_results = 0x00393bb0u;
static const uint32_t thunk_logon_users = 0x00393bbbu;
static const uint32_t thunk_service_info = 0x00393bc6u;
static const uint32_t thunk_task_continue = 0x00393b80u;
static const uint32_t thunk_task_close = 0x00393b8bu;
static const uint32_t thunk_mutelist_get = 0x00393da9u;
static const uint32_t thunk_mutelist_startup = 0x00393db8u;
static const uint32_t thunk_notification = 0x00393ca8u;
static const uint32_t thunk_friends_startup = 0x00393cd7u;
static const uint32_t thunk_friends_enumerate = 0x00393ce2u;
static const uint32_t thunk_friends_latest = 0x00393cf8u;
static const uint32_t thunk_friends_finish = 0x00393cedu;
static const uint32_t thunk_friends_title_name = 0x00393d03u;
static const uint32_t thunk_friends_remove = 0x00393d0eu;
static const uint32_t thunk_friends_request = 0x00393d19u;
static const uint32_t thunk_friends_invite = 0x00393d3bu;
static const uint32_t thunk_friends_revoke = 0x00393d5cu;
static const uint32_t thunk_friends_answer_request = 0x00393d7du;
static const uint32_t thunk_friends_answer_invite = 0x00393d88u;
static const uint32_t thunk_friends_join = 0x00393d93u;
static const uint32_t thunk_friends_accepted = 0x00393d9eu;
static const uint32_t thunk_same_title = 0x00393c9du;
static const uint32_t thunk_session_create = 0x00393be7u;
static const uint32_t thunk_session_update = 0x00393bf6u;
static const uint32_t thunk_session_info = 0x00393c26u;
static const uint32_t thunk_session_delete = 0x00393c31u;
static const uint32_t thunk_session_find = 0x00393c4fu;
static const uint32_t thunk_search = 0x00393c6du;
static const uint32_t thunk_search_results = 0x00393c7cu;
static const uint32_t thunk_search_parse = 0x00393c87u;
static const uint32_t thunk_search_len = 0x00393c92u;
static const uint32_t thunk_feedback = 0x00393e07u;
static const uint32_t thunk_stat_write = 0x00393e37u;
static const uint32_t thunk_stat_read = 0x00393e42u;
static const uint32_t thunk_stat_read_result = 0x00393e4du;
static const uint32_t thunk_leader = 0x00393e5cu;
static const uint32_t thunk_leader_results = 0x00393e6bu;
static const uint32_t thunk_string_verify = 0x00397394u;
static const uint32_t thunk_register_key = 0x00380f89u;
static const uint32_t thunk_unregister_key = 0x00380f94u;
static const uint32_t thunk_qos_listen = 0x00380fd8u;
static const uint32_t thunk_qos_lookup = 0x00380fe7u;
static const uint32_t thunk_qos_release = 0x00381003u;
static const uint32_t thunk_random = 0x00380f7eu;
static const uint32_t thunk_title_xnaddr = 0x0038100eu;
static const uint32_t thunk_link_status = 0x002f9e3du;
static const uint32_t thunk_xnet_startup = 0x00381331u;
static const uint32_t thunk_wsa_startup = 0x00381348u;
static const uint32_t thunk_xonline_startup = 0x003941ceu;
static const uint32_t thunk_xonline_cleanup = 0x003942cbu;

/* Transport seam (live_transport.c): the guest API must forward its addresses
   here and nothing else. */
static uint32_t transport_calls[8];
static unsigned transport_count;
static void transport_stub(void) {}

RecompFunction recomp_live_transport_lookup(uint32_t guest_address)
{
    if (transport_count < sizeof transport_calls / sizeof transport_calls[0])
        transport_calls[transport_count] = guest_address;
    ++transport_count;
    return transport_stub;
}

/* The transport's QoS probes, stood in for here: the guest-side copy and the
   pending countdown are what this test checks, and the transport's own test
   drives the wire. Every start reports the shipped 50 ms unless a test asks
   for pending entries and sets their results. */
static RecompLiveQosEntry qos_stub_entries[RECOMP_LIVE_MAX_RESULTS];
static uint32_t qos_stub_addresses[RECOMP_LIVE_MAX_RESULTS];
static uint32_t qos_stub_count;
static bool qos_stub_pending_start;
static unsigned qos_starts;
static unsigned qos_stops;

bool recomp_live_transport_qos_start(unsigned slot, const uint32_t *virtual_inas, uint32_t count)
{
    (void)slot;
    ++qos_starts;
    qos_stub_count = count < RECOMP_LIVE_MAX_RESULTS ? count : RECOMP_LIVE_MAX_RESULTS;
    for (uint32_t i = 0u; i < qos_stub_count; ++i) {
        qos_stub_addresses[i] = virtual_inas != NULL ? virtual_inas[i] : 0u;
        memset(&qos_stub_entries[i], 0, sizeof qos_stub_entries[i]);
        qos_stub_entries[i].state = qos_stub_pending_start ? RECOMP_LIVE_QOS_PENDING
                                                           : RECOMP_LIVE_QOS_ANSWERED;
        qos_stub_entries[i].rtt_min_ms = 50u;
        qos_stub_entries[i].rtt_med_ms = 50u;
    }
    qos_stub_pending_start = false;
    return true;
}

uint32_t recomp_live_transport_qos_results(unsigned slot, RecompLiveQosEntry *out, uint32_t capacity, bool *done)
{
    (void)slot;
    const uint32_t count = qos_stub_count < capacity ? qos_stub_count : capacity;
    bool settled = true;
    for (uint32_t i = 0u; i < qos_stub_count; ++i) {
        if (qos_stub_entries[i].state == RECOMP_LIVE_QOS_PENDING) settled = false;
        if (i < count) out[i] = qos_stub_entries[i];
    }
    if (done != NULL) *done = settled;
    return count;
}

void recomp_live_transport_qos_stop(unsigned slot)
{
    (void)slot;
    ++qos_stops;
}

/* The transport's peer table, which a logoff forgets. */
static unsigned forget_calls;
static uint32_t forget_ina;

void recomp_live_transport_forget(uint32_t virtual_ina)
{
    ++forget_calls;
    forget_ina = virtual_ina;
}

/* Rollback session state for testing hidden-rerun suppression and rollback-safe handles. */
static bool stub_rollback_active;
static bool stub_rollback_hidden;
static uint32_t stub_rollback_frame;

bool recomp_live_rollback_active(void) { return stub_rollback_active; }
bool recomp_live_rollback_hidden(void) { return stub_rollback_hidden; }
uint32_t recomp_live_rollback_frame(void) { return stub_rollback_frame; }

/* DOA TV (live_tv.c) is not linked: nothing spectates and there is nothing to reset. */
void recomp_live_tv_tick(uint64_t now_ms) { (void)now_ms; }
void recomp_live_tv_reset(void) {}
void recomp_live_tv_on_logoff(void) {}
bool recomp_live_tv_spectating(void) { return false; }

static unsigned session_update_calls;
static const RecompLiveBackend *session_update_inner;
static RecompLiveRequest counting_session_update(void *self, const uint8_t kid[8],
    const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS], const uint8_t *attributes, uint32_t attributes_size)
{
    ++session_update_calls;
    return session_update_inner->session_update(self, kid, slots, attributes, attributes_size);
}

static unsigned detached_mutations;
static RecompLiveRequest counting_friend_request(void *self, uint64_t xuid)
{
    (void)self;
    (void)xuid;
    ++detached_mutations;
    return 0u;
}
static RecompLiveRequest counting_friend_answer(void *self, uint64_t xuid, RecompLiveAnswer answer)
{
    (void)self;
    (void)xuid;
    (void)answer;
    ++detached_mutations;
    return 0u;
}
static RecompLiveRequest counting_friend_remove(void *self, uint64_t xuid)
{
    (void)self;
    (void)xuid;
    ++detached_mutations;
    return 0u;
}
static RecompLiveRequest counting_game_invite(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count)
{
    (void)self;
    (void)kid;
    (void)xuids;
    (void)count;
    ++detached_mutations;
    return 0u;
}
static RecompLiveRequest counting_revoke_invite(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count)
{
    (void)self;
    (void)kid;
    (void)xuids;
    (void)count;
    ++detached_mutations;
    return 0u;
}
static RecompLiveRequest counting_answer_invite(void *self, uint64_t xuid, RecompLiveAnswer answer)
{
    (void)self;
    (void)xuid;
    (void)answer;
    ++detached_mutations;
    return 0u;
}

/* A hostile matchmaker: the backend's own answers, with one field changed. */
static const RecompLiveBackend *corrupt_inner;
static RecompLiveBackend corrupt_backend;

static uint32_t corrupting_results(void *self, RecompLiveRequest id, RecompLiveSession *out, uint32_t capacity)
{
    const uint32_t count = corrupt_inner->results(self, id, out, capacity);
    if (count != 0u) memset(out[0].attributes + 24u, 0x41, 34u); /* no terminator in a 34-byte field */
    return count;
}

static uint32_t corrupting_stats(void *self, RecompLiveRequest id, RecompLiveLeaderRow *out, uint32_t capacity)
{
    const uint32_t count = corrupt_inner->stat_results(self, id, out, capacity);
    if (count != 0u) {
        out[0].stats[0].id = 1u;
        out[0].stats[0].type = 5u; /* not one of the library's numeric types */
        out[0].stats[0].value = 0x1234;
    }
    return count;
}

/* A backend that reports more friends than it was given room for. */
static uint32_t inflating_friends(void *self, RecompLiveFriend *out, uint32_t capacity)
{
    return corrupt_inner->friends(self, out, capacity) + 50u;
}

static unsigned corrupt_polls;

static RecompLiveStatus corrupting_poll(void *self, RecompLiveRequest id, uint32_t *hresult)
{
    if (corrupt_polls != 0u) {
        --corrupt_polls;
        if (hresult != NULL) *hresult = 0x00001234u; /* not an HRESULT failure */
        return RECOMP_LIVE_FAILED;
    }
    return corrupt_inner->poll(self, id, hresult);
}

/* A backend that refuses one record's write (the in-memory backend refuses
   XUID 0) and counts the polls of that record's and the last record's request.
   A task that stops at the first refusal never polls the later ones. */
static const RecompLiveBackend *refuse_inner;
static RecompLiveBackend refuse_backend;
static RecompLiveRequest refuse_request;
static RecompLiveRequest tail_request;
static unsigned refuse_polls;
static unsigned tail_polls;

static RecompLiveRequest refusing_stat_write(void *self, uint32_t board, uint64_t xuid,
    const RecompLiveStat *stats, uint32_t count)
{
    const bool refused = board == REFUSE_BOARD + 2u;
    const RecompLiveRequest request = refuse_inner->stat_write(self, board, refused ? 0u : xuid, stats, count);
    if (refused) refuse_request = request;
    if (board == REFUSE_BOARD + 4u) tail_request = request;
    return request;
}

static RecompLiveStatus refusing_poll(void *self, RecompLiveRequest id, uint32_t *hresult)
{
    if (id != 0u) {
        if (id == refuse_request) ++refuse_polls;
        if (id == tail_request) ++tail_polls;
    }
    return refuse_inner->poll(self, id, hresult);
}

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram = NULL;
static uint8_t guest[GUEST_BYTES];
static uint32_t heap_cursor = HEAP_START;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (width > GUEST_BYTES || address > GUEST_BYTES - width) abort();
    return &guest[address];
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

uint32_t recomp_kernel_allocate_pool(uint32_t size)
{
    const uint32_t aligned = (heap_cursor + 15u) & ~15u;
    if (aligned + size > GUEST_BYTES) abort();
    heap_cursor = aligned + size;
    return aligned;
}

static int failures;
static void check(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static uint32_t peek32(uint32_t address)
{
    uint32_t value;
    memcpy(&value, &guest[address], sizeof value);
    return value;
}

static uint16_t peek16(uint32_t address)
{
    uint16_t value;
    memcpy(&value, &guest[address], sizeof value);
    return value;
}

static int64_t peek64(uint32_t address)
{
    int64_t value;
    memcpy(&value, &guest[address], sizeof value);
    return value;
}

static void poke32(uint32_t address, uint32_t value)
{
    memcpy(&guest[address], &value, sizeof value);
}

/* save_blob_decrypt's stand-in (0x216e0): the save's first six bytes name
   the MAC it was keyed to, or the roamable key. Like the game's, it fills the
   title MAC cache on first use, steps the data past its seed, deciphers in
   place whether or not the key was right (inverting under the right key, into
   garbage under a wrong one) and keeps the pad length it read in its roamable
   argument (0x217a6). A wrong key fails the pad check unless wrong_pad_passes,
   as one in 256 do; save_game_read then fails the save on its trailer. */
enum {
    BLOB = 0x7a00,
    BLOB_DATA_AT = 0x7b00,
    BLOB_SIZE_AT = 0x7b04,
    BLOB_BYTES = 48u,
    TITLE_MAC_AT = 0x007cac5cu,
    TRAILER_AT = 0x003c1e00u,
    TRAILER_BYTES = 0x17u,
    DECRYPT_FAILED = 0xfffffffau,
};
static const uint8_t current_mac[6] = {0x00u, 0x50u, 0xf2u, 1u, 2u, 3u};
static const uint8_t former_mac[6] = {0x00u, 0x50u, 0xf2u, 4u, 5u, 6u};
static const uint8_t roamable_key[6] = "roam!";
static const char test_trailer[TRAILER_BYTES + 1u] = "test trailer, not game";
static unsigned decrypt_calls;
static int wrong_pad_passes;
static int retry_fails; /* the second call fails its pad check, as a wrong key usually does */

void sub_000216E0(void)
{
    ++decrypt_calls;
    const uint32_t esp = recomp_runtime.registers.esp;
    const uint32_t data_at = peek32(esp + 4u), size_at = peek32(esp + 8u);
    const int roamable = guest[esp + 12u] != 0u;
    if (!roamable && guest[TITLE_MAC_AT + 6u] == 0u) {
        memcpy(&guest[TITLE_MAC_AT], current_mac, sizeof current_mac);
        guest[TITLE_MAC_AT + 6u] = 1u;
    }
    const uint32_t data = peek32(data_at), size = peek32(size_at);
    const int keyed = memcmp(&guest[data], roamable ? roamable_key : &guest[TITLE_MAC_AT], 6u) == 0;
    const int pad_ok = (keyed || wrong_pad_passes) && !(retry_fails && decrypt_calls == 2u);
    for (uint32_t i = 0u; i < size; ++i)
        guest[data + i] ^= retry_fails && decrypt_calls == 2u ? 0x33u : keyed ? 0xffu : 0x0fu;
    poke32(data_at, data + 4u);
    poke32(size_at, size - 4u);
    guest[esp + 12u] = pad_ok ? 0u : 0xa5u;
    recomp_runtime.registers.esp = esp + 4u;
    recomp_runtime.registers.eax = pad_ok ? 0u : DECRYPT_FAILED;
}

/* Calls the decrypt as save_game_read (0x21c50) does, on a save keyed to key
   whose plaintext ends in the trailer. */
static uint32_t decrypt_save(const uint8_t key[6], int roamable)
{
    memcpy(&guest[TRAILER_AT], test_trailer, TRAILER_BYTES);
    memset(&guest[BLOB], 0x5a, BLOB_BYTES);
    memcpy(&guest[BLOB], key, 6u);
    for (unsigned i = 0u; i < TRAILER_BYTES; ++i)
        guest[BLOB + BLOB_BYTES - TRAILER_BYTES + i] = (uint8_t)~(uint8_t)test_trailer[i];
    poke32(BLOB_DATA_AT, BLOB);
    poke32(BLOB_SIZE_AT, BLOB_BYTES);
    decrypt_calls = 0u;
    RecompFunction function = recomp_live_lookup(0x000216e0u);
    if (function == NULL) {
        check("save_blob_decrypt is bound", 0);
        return DECRYPT_FAILED;
    }
    recomp_runtime.registers.esp = STACK;
    poke32(STACK, 0xdeadbeefu);
    poke32(STACK + 4u, BLOB_DATA_AT);
    poke32(STACK + 8u, BLOB_SIZE_AT);
    poke32(STACK + 12u, roamable ? 1u : 0u);
    function();
    check("the decrypt returns as cdecl", recomp_runtime.registers.esp == STACK + 4u);
    return recomp_runtime.registers.eax;
}

/* The save deciphered once under its own key, from the bytes it held, and
   stepped past its seed once: its plaintext ends in the trailer. */
static int deciphered_once(void)
{
    if (peek32(BLOB_DATA_AT) != BLOB + 4u || peek32(BLOB_SIZE_AT) != BLOB_BYTES - 4u) return 0;
    return memcmp(&guest[BLOB + BLOB_BYTES - TRAILER_BYTES], test_trailer, TRAILER_BYTES) == 0;
}

static int title_mac_is(const uint8_t mac[6])
{
    return memcmp(&guest[TITLE_MAC_AT], mac, 6u) == 0 && guest[TITLE_MAC_AT + 6u] == 1u;
}

static int former_mac_set = 1;

static bool former_local_user(void *self, RecompLiveUser *user)
{
    (void)self;
    memset(user, 0, sizeof *user);
    user->xuid = 0x0009000000030201ull;
    memcpy(user->address.mac, current_mac, sizeof current_mac);
    if (former_mac_set) memcpy(user->former_mac, former_mac, sizeof former_mac);
    return true;
}

static void test_profile_former_mac(const RecompLiveBackend *inner)
{
    static const uint8_t junk[6] = {1u, 2u, 3u, 4u, 5u, 6u};
    RecompLiveBackend backend = *inner;
    backend.local_user = former_local_user;
    recomp_live_backend_set(&backend);
    memset(&guest[TITLE_MAC_AT], 0, 8u);

    /* A boot before logon: the first load fills the MAC cache. */
    check("a 0.7.1 profile under the current MAC loads at once", decrypt_save(current_mac, 0) == 0u &&
        decrypt_calls == 1u && deciphered_once() && title_mac_is(current_mac));
    check("a 0.7.2 profile loads under the former MAC, its roamable argument put back",
        decrypt_save(former_mac, 0) == 0u && decrypt_calls == 2u && deciphered_once());
    check("and the next save uses the current MAC again", title_mac_is(current_mac));
    wrong_pad_passes = 1;
    check("a wrong key that passes the pad check is retried by the trailer",
        decrypt_save(former_mac, 0) == 0u && decrypt_calls == 2u && deciphered_once() &&
        title_mac_is(current_mac));
    /* A pad-valid first pass with no trailer, and a retry that fails: the first
       pass's plaintext, words and result stay. */
    retry_fails = 1;
    const uint32_t kept = decrypt_save(junk, 0);
    check("a failed retry keeps a pad-valid first decrypt", kept == 0u && decrypt_calls == 2u &&
        peek32(BLOB_DATA_AT) == BLOB + 4u && peek32(BLOB_SIZE_AT) == BLOB_BYTES - 4u &&
        guest[STACK + 12u] == 0u && title_mac_is(current_mac));
    int plain = memcmp(&guest[BLOB], (const uint8_t[]){1u ^ 0x0fu, 2u ^ 0x0fu, 3u ^ 0x0fu}, 3u) == 0;
    for (unsigned i = 6u; i < BLOB_BYTES - TRAILER_BYTES; ++i) plain &= guest[BLOB + i] == (0x5au ^ 0x0fu);
    for (unsigned i = 0u; i < TRAILER_BYTES; ++i)
        plain &= guest[BLOB + BLOB_BYTES - TRAILER_BYTES + i] == ((uint8_t)~(uint8_t)test_trailer[i] ^ 0x0fu);
    check("and its buffer is the first pass's", plain);
    retry_fails = 0;
    wrong_pad_passes = 0;
    check("a save under neither MAC still fails", decrypt_save(junk, 0) == DECRYPT_FAILED &&
        decrypt_calls == 2u && title_mac_is(current_mac));
    check("a roamable save loads once", decrypt_save(roamable_key, 1) == 0u && decrypt_calls == 1u &&
        deciphered_once());
    check("a roamable save is not retried", decrypt_save(junk, 1) == DECRYPT_FAILED && decrypt_calls == 1u);
    former_mac_set = 0;
    check("an account with no former MAC is not retried", decrypt_save(former_mac, 0) == DECRYPT_FAILED &&
        decrypt_calls == 1u);
    former_mac_set = 1;
    recomp_live_backend_set(inner);
}

/* Compares a NUL-terminated UTF-16 string the guest holds with ASCII text. */
static int wide_equals(uint32_t address, const char *text)
{
    for (unsigned i = 0u;; ++i) {
        const uint16_t unit = peek16(address + i * 2u);
        const unsigned expected = (unsigned char)text[i];
        if (unit != expected) return 0;
        if (expected == 0u) return 1;
    }
}

/* Calls a thunk with stdcall arguments at ESP and checks the cleanup the
   thunk's RET performs. */
static uint32_t call(uint32_t address, const uint32_t *arguments, unsigned count)
{
    RecompFunction function = recomp_live_lookup(address);
    if (function == NULL) {
        fprintf(stderr, "FAIL unbound thunk %08x\n", address);
        ++failures;
        return 0xffffffffu;
    }
    recomp_runtime.registers.esp = STACK;
    recomp_runtime.registers.eax = 0u;
    poke32(STACK, 0xdeadbeefu);
    for (unsigned i = 0u; i < count; ++i) poke32(STACK + 4u * (i + 1u), arguments[i]);
    function();
    const uint32_t result = recomp_runtime.registers.eax;
    if (recomp_runtime.registers.esp != STACK + 4u + 4u * count) {
        fprintf(stderr, "FAIL cleanup %08x argc %u esp %08x\n", address, count, recomp_runtime.registers.esp);
        ++failures;
    }
    return result;
}

static uint32_t call0(uint32_t address)
{
    return call(address, NULL, 0u);
}

static uint32_t call1(uint32_t address, uint32_t a0)
{
    const uint32_t arguments[1] = {a0};
    return call(address, arguments, 1u);
}

static uint32_t call2(uint32_t address, uint32_t a0, uint32_t a1)
{
    const uint32_t arguments[2] = {a0, a1};
    return call(address, arguments, 2u);
}

static void close_task(uint32_t handle)
{
    if (handle != 0u && handle != 0xffffffffu) check("task closes", call1(thunk_task_close, handle) == 0u);
}

/* The runner's online-mode hook: a logon turns it on, closing the logon task off. */
static unsigned online_changes;
static bool online_last;
static void note_online(bool online)
{
    ++online_changes;
    online_last = online;
}

/* One attribute record of the game's create/update array (27 x 16 bytes). */
static void set_attribute(unsigned index, uint32_t id, uint32_t value, uint32_t length)
{
    const uint32_t entry = ATTRIBUTES + index * 16u;
    poke32(entry + 0x0u, id);
    poke32(entry + 0x4u, 1u);
    poke32(entry + 0x8u, value);
    poke32(entry + 0xcu, length);
}

/* The 27 attributes the game hands XOnlineMatchSessionCreate: integers at 0,
   a wide string at 3 and the blob at 19. */
static void build_attributes(void)
{
    memset(&guest[ATTRIBUTES], 0, 27u * 16u);
    const uint8_t wide[6] = {'D', 0u, '2', 0u, 0u, 0u};
    memcpy(&guest[WIDE_SOURCE], wide, sizeof wide);
    memcpy(&guest[BLOB_SOURCE], "BLOB", 4u);
    set_attribute(0u, 1u, 7u, 0u); /* an 8-byte integer */
    set_attribute(1u, 2u, 0u, 0u);
    set_attribute(2u, 3u, 0u, 0u);
    for (unsigned i = 3u; i <= 11u; ++i) set_attribute(i, 0x00100000u + i, i == 3u ? WIDE_SOURCE : 0u, 0u);
    for (unsigned i = 12u; i <= 18u; ++i) set_attribute(i, 0x00000000u + i, 0u, 0u);
    set_attribute(19u, 0x00200012u, BLOB_SOURCE, 4u);
}

/* The game's stat request record: 0x18 bytes with the stat array at +0x14. */
static void set_stat_record(uint32_t address, uint64_t xuid, uint32_t board, uint32_t count, uint32_t array)
{
    poke32(address + 0x00u, (uint32_t)xuid);
    poke32(address + 0x04u, (uint32_t)(xuid >> 32));
    poke32(address + 0x0cu, board);
    poke32(address + 0x10u, count);
    poke32(address + 0x14u, array);
}

static void set_stat_entry(uint32_t address, uint16_t id, uint8_t type, int64_t value)
{
    uint8_t entry[16];
    memset(entry, 0, sizeof entry);
    memcpy(entry, &id, sizeof id);
    const uint32_t type_word = type;
    memcpy(entry + 4, &type_word, sizeof type_word);
    memcpy(entry + 8, &value, sizeof value);
    memcpy(&guest[address], entry, sizeof entry);
}

static uint32_t wait_task(uint32_t handle)
{
    return call1(thunk_task_continue, handle);
}

/* A presence counter over the in-memory backend. The game calls
   XOnlineNotificationSetState every frame; the shim must report only changes,
   as the retail library's kernel change bits do. */
static const RecompLiveBackend *presence_inner;
static unsigned presence_calls;
static RecompLiveBackend presence_backend;

static unsigned logoff_calls;

static void counting_logoff(void *self)
{
    ++logoff_calls;
    if (presence_inner != NULL && presence_inner->logoff != NULL) presence_inner->logoff(self);
}

static void counting_presence(void *self, uint32_t state, const uint8_t kid[8])
{
    ++presence_calls;
    if (presence_inner != NULL && presence_inner->presence != NULL)
        presence_inner->presence(self, state, kid);
}

/* A friend list that changes between queries: the open friends enumerate task
   must ask the service again, or the game keeps the list it copied at sign-in.
   Ann's joinable bit flips on every query, the way a friend leaving and
   re-entering a session does. */
static const RecompLiveBackend *refresh_inner;
static unsigned refresh_queries;
static RecompLiveBackend refresh_backend;

static RecompLiveRequest counting_friends_enumerate(void *self)
{
    ++refresh_queries;
    return refresh_inner->friends_enumerate(self);
}

static bool refresh_fails;

static RecompLiveStatus refresh_poll(void *self, RecompLiveRequest id, uint32_t *hresult)
{
    if (refresh_fails) {
        if (hresult != NULL) *hresult = 0x80004005u;
        return RECOMP_LIVE_FAILED;
    }
    return refresh_inner->poll(self, id, hresult);
}

static uint32_t toggling_friends(void *self, RecompLiveFriend *out, uint32_t capacity)
{
    const uint32_t count = refresh_inner->friends(self, out, capacity);
    if (count != 0u) {
        if ((refresh_queries & 1u) != 0u) out[0].flags &= ~RECOMP_LIVE_FRIEND_JOINABLE;
        else out[0].flags |= RECOMP_LIVE_FRIEND_JOINABLE;
    }
    return count;
}

/* Counts the stat reads a backend starts and the requests released, to see
   that a read the task cannot hold is not left open. */
static RecompLiveBackend leak_backend;
static unsigned stat_reads_started, requests_released;

static RecompLiveRequest leak_stat_read(void *self, uint32_t board, const uint64_t *xuids, uint32_t count)
{
    ++stat_reads_started;
    return presence_inner->stat_read(self, board, xuids, count);
}

static void leak_release(void *self, RecompLiveRequest id)
{
    ++requests_released;
    presence_inner->release(self, id);
}

/* The session players the shim reports, from the game's own table. */
static unsigned members_calls;
static uint32_t members_count;
static uint64_t members_seen[8];
static uint8_t members_kid[8];

static void counting_members(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count)
{
    (void)self;
    ++members_calls;
    members_count = count;
    memcpy(members_kid, kid, 8u);
    if (count != 0u) memcpy(members_seen, xuids, count * sizeof xuids[0]);
}

static void set_session_player(uint32_t slot, uint64_t xuid)
{
    memcpy(&guest[0x00f096f8u + slot * 0x5eu + 0x24u], &xuid, sizeof xuid);
}

/* The 27 attribute specs XOnlineMatchSearchResultsLen is called with
   (0x7bfd00): 3 integers, 9 wide strings of 34, 5 integers, the blob of 8,
   one integer and 8 more wide strings. */
static void build_search_specs(void)
{
    for (unsigned i = 0u; i < 27u; ++i) {
        uint32_t id = 0u, size = 8u;
        if ((i >= 3u && i <= 11u) || i >= 19u) {
            id = 0x00100000u;
            size = 34u;
        } else if (i == 17u) {
            id = 0x00200000u;
            size = 8u;
        }
        poke32(SPECS + i * 8u, id);
        poke32(SPECS + i * 8u + 4u, size);
    }
}

int main(void)
{
    /* Without a backend the guest keeps its own library. */
    check("live is off with no backend", recomp_live_lookup(thunk_get_users) == NULL);
    check("nothing is forwarded with no backend", recomp_live_lookup(0x00381019u) == NULL);

    recomp_live_backend_local_reset();
    presence_inner = recomp_live_backend_local();
    presence_backend = *presence_inner;
    presence_backend.presence = counting_presence;
    presence_backend.logoff = counting_logoff;
    presence_backend.members = counting_members;
    recomp_live_backend_set(&presence_backend);

    /* Transport addresses forward to the transport seam; the rest do not. */
    transport_count = 0u;
    check("socket forwards to the transport", recomp_live_lookup(0x00381019u) == transport_stub);
    check("sendto forwards to the transport", recomp_live_lookup(0x003810c0u) == transport_stub);
    check("XnAddrToInAddr forwards to the transport", recomp_live_lookup(0x00380f9fu) == transport_stub);
    check("three forwards", transport_count == 3u && transport_calls[0] == 0x00381019u &&
        transport_calls[1] == 0x003810c0u && transport_calls[2] == 0x00380f9fu);
    transport_count = 0u;
    check("XOnlineGetUsers stays with the guest API", recomp_live_lookup(thunk_get_users) != NULL &&
        recomp_live_lookup(thunk_get_users) != transport_stub && transport_count == 0u);

    /* --- account select and logon --- */
    check("account select", call2(thunk_get_users, USERS, OUT) == 0u);
    const uint64_t local_xuid = 0x0009000000a1b2c2ull;
    uint64_t seen_xuid;
    memcpy(&seen_xuid, &guest[USERS], sizeof seen_xuid);
    check("one user", peek32(OUT) == 1u && peek32(USERS + 0x08u) == 0u);
    check("user xuid", seen_xuid == local_xuid);
    check("user gamertag", strcmp((const char *)&guest[USERS + 0x0cu], "LocalPlayer") == 0);
    uint64_t bound_xuid;
    memcpy(&bound_xuid, &guest[PROFILE_XUID], sizeof bound_xuid);
    check("profile is bound to the account", bound_xuid == local_xuid);

    uint32_t service_ids[5] = {1u, 2u, 6u, 14u, 15u};
    memcpy(&guest[REQUEST], service_ids, sizeof service_ids);
    uint32_t logon_args[5] = {USERS, REQUEST, 5u, 0u, TASK_OUT};
    recomp_live_online_hook = note_online;
    check("logon returns S_OK", call(thunk_logon, logon_args, 5u) == 0u);
    const uint32_t logon_task = peek32(TASK_OUT);
    check("logon returns a task", logon_task != 0u && logon_task != 0xffffffffu);
    check("logon reports online", online_changes == 1u && online_last);
    check("logon completes", wait_task(logon_task) == TASK_LOGON);
    check("logon results", call1(thunk_logon_results, logon_task) == TASK_LOGON);
    /* The game's array is on its stack, so the logon users are a lasting copy. */
    const uint32_t logon_users = call0(thunk_logon_users);
    uint64_t logon_xuid = 0u;
    if (logon_users != 0u) memcpy(&logon_xuid, &guest[logon_users], sizeof logon_xuid);
    check("logon users are a copy of the account array", logon_users != 0u && logon_users != USERS &&
        logon_xuid == local_xuid);
    check("the user's logon succeeded", logon_users != 0u && peek32(logon_users + 0x6cu) == 0u);
    check("services are available", call2(thunk_service_info, 1u, 0u) == 0u &&
        call2(thunk_service_info, 14u, 0u) == 0u);
    close_task(logon_task);
    check("closing the logon task reports offline", online_changes == 2u && !online_last);
    check("closing the logon task logs the backend off", logoff_calls == 1u);

    /* The account page can put the account in another of the four user slots;
       the logon user record has to land there. */
    memset(&guest[USERS2], 0, 4u * 0x70u);
    memcpy(&guest[USERS2 + 0x70u], &guest[USERS], 0x70u);
    logon_args[0] = USERS2;
    check("logon at slot 1 returns S_OK", call(thunk_logon, logon_args, 5u) == 0u);
    const uint32_t slot_task = peek32(TASK_OUT);
    check("logon at slot 1 completes", wait_task(slot_task) == TASK_LOGON);
    const uint32_t slot_users = call0(thunk_logon_users);
    check("logon users are a copy of the slot-1 array", slot_users != 0u && slot_users != USERS2);
    uint64_t slot_xuid = 0u;
    if (slot_users != 0u) memcpy(&slot_xuid, &guest[slot_users + 0x70u], sizeof slot_xuid);
    check("the user is written at its slot", slot_xuid == local_xuid &&
        peek32(slot_users) == 0u && peek32(slot_users + 0x70u + 0x6cu) == 0u);
    close_task(slot_task);

    /* Notification is a presence change, not a per-frame packet. */
    presence_calls = 0u;
    check("notification state", call(thunk_notification,
        (const uint32_t[]){0u, 1u, 0u, 0u, 2u, 0u}, 6u) == 0u);
    check("notification reports once", presence_calls == 1u);
    check("same notification state", call(thunk_notification,
        (const uint32_t[]){0u, 1u, 0u, 0u, 2u, 0u}, 6u) == 0u);
    check("unchanged state is not reported", presence_calls == 1u);
    check("session notification state", call(thunk_notification,
        (const uint32_t[]){0u, 0x13u, 0x11223344u, 0x55667788u, 2u, 0u}, 6u) == 0u);
    check("changed state is reported", presence_calls == 2u);
    check("repeated session state is not reported", call(thunk_notification,
        (const uint32_t[]){0u, 0x13u, 0x11223344u, 0x55667788u, 2u, 0u}, 6u) == 0u &&
        presence_calls == 2u);

    /* The session's players go to the backend as the game's table holds them,
       on a change only: a host's own list is what the matchmaker trusts. */
    members_calls = 0u;
    poke32(0x00f099ecu, 2u);
    set_session_player(0u, 0x0009000000a1b2c2ull);
    set_session_player(1u, 0x0009000000c3d4e5ull);
    call(thunk_notification, (const uint32_t[]){0u, 0x13u, 0x11223344u, 0x55667788u, 2u, 0u}, 6u);
    check("session players are reported", members_calls == 1u && members_count == 2u &&
        members_seen[0] == 0x0009000000a1b2c2ull && members_seen[1] == 0x0009000000c3d4e5ull &&
        members_kid[0] == 0x44u && members_kid[7] == 0x55u);
    call(thunk_notification, (const uint32_t[]){0u, 0x13u, 0x11223344u, 0x55667788u, 2u, 0u}, 6u);
    check("unchanged session players are not reported", members_calls == 1u);
    /* A host's game sets no presence when a player joins it: the per-frame
       XOnlineTaskContinue poll finds the joiner. */
    poke32(0x00f099ecu, 3u);
    set_session_player(2u, 0x0009000000f60718ull);
    call1(thunk_task_continue, 0x12345678u);
    check("a joiner is reported without a presence call", members_calls == 2u && members_count == 3u &&
        members_seen[2] == 0x0009000000f60718ull);
    poke32(0x00f099ecu, 9u); /* past the 8 slots: only those are read */
    call(thunk_notification, (const uint32_t[]){0u, 0x13u, 0x11223344u, 0x55667788u, 2u, 0u}, 6u);
    check("the count is capped at the table", members_count <= 8u);
    call(thunk_notification, (const uint32_t[]){0u, 1u, 0u, 0u, 2u, 0u}, 6u);
    check("leaving the session reports no players", members_count == 0u);
    poke32(0x00f099ecu, 0u);
    memset(&guest[0x00f096f8u], 0, 8u * 0x5eu);

    /* The retail notification context must be refused, or friends invites
       switch to the library internals and create retail task objects this
       shim cannot poll. */
    memset(&guest[OUT], 0, 0x40u);
    check("notification context is refused", recomp_live_lookup(0x00395bb4u) != NULL &&
        call(0x00395bb4u, (const uint32_t[]){0u, 0u, 0u, 0u, 0u, 0u, 0u, OUT}, 8u) == E_FAIL &&
        peek32(OUT) == 0u);

    /* --- mutelist (logon aborts without it) --- */
    check("mutelist startup returns S_OK", call2(thunk_mutelist_startup, 0u, TASK_OUT) == 0u);
    const uint32_t mutelist_start = peek32(TASK_OUT);
    check("mutelist startup task", mutelist_start != 0u);
    check("mutelist startup completes", wait_task(mutelist_start) == TASK_IDLE);
    close_task(mutelist_start);
    const uint32_t mutelist_args[6] = {0u, 250u, 0u, TASK_OUT, MUTES, COUNT_OUT};
    check("mutelist get returns S_OK", call(thunk_mutelist_get, mutelist_args, 6u) == 0u);
    const uint32_t mutelist_task = peek32(TASK_OUT);
    check("mutelist get completes", wait_task(mutelist_task) == TASK_SUCCESS);
    uint64_t muted;
    memcpy(&muted, &guest[MUTES], sizeof muted);
    check("mutelist has the muted player", peek32(COUNT_OUT) == 1u && muted == 0x0009000000a1b2c5ull);
    close_task(mutelist_task);

    /* --- create a session (27 attributes: integer, wide string, blob) --- */
    build_attributes();
    const uint32_t create_args[8] = {1u, 3u, 0u, 0u, 27u, ATTRIBUTES, 0u, TASK_OUT};
    check("session create returns S_OK", call(thunk_session_create, create_args, 8u) == 0u);
    const uint32_t create_task = peek32(TASK_OUT);
    check("session create task", create_task != 0u && create_task != 0xffffffffu);
    check("session create completes", wait_task(create_task) == TASK_SUCCESS);
    check("session info", call(thunk_session_info,
        (const uint32_t[]){create_task, KID_OUT, KEY_OUT}, 3u) == 0u);
    uint8_t kid[8], key[16];
    memcpy(kid, &guest[KID_OUT], sizeof kid);
    memcpy(key, &guest[KEY_OUT], sizeof key);
    int kid_nonzero = 0, key_nonzero = 0;
    for (unsigned i = 0u; i < sizeof kid; ++i) kid_nonzero |= kid[i] != 0u;
    for (unsigned i = 0u; i < sizeof key; ++i) key_nonzero |= key[i] != 0u;
    check("session id", kid_nonzero && key_nonzero);

    /* Find the created session and read the packed attributes back.
       XOnlineMatchSearchGetResults(task, &array, &count): the middle argument
       receives the pointer array. */
    const uint32_t find_args[4] = {peek32(KID_OUT), peek32(KID_OUT + 4u), 0u, TASK_OUT};
    check("find returns S_OK", call(thunk_session_find, find_args, 4u) == 0u);
    const uint32_t find_task = peek32(TASK_OUT);
    check("find task", find_task != 0u && find_task != 0xffffffffu);
    check("find completes", wait_task(find_task) == TASK_SUCCESS);
    check("find results", call(thunk_search_results,
        (const uint32_t[]){find_task, RESULT_ARRAY, COUNT_OUT}, 3u) == 0u &&
        peek32(COUNT_OUT) == 1u);
    const uint32_t found = peek32(peek32(RESULT_ARRAY));
    check("found record kid", memcmp(&guest[found + 0x04u], kid, sizeof kid) == 0);
    check("found record key", memcmp(&guest[found + 0x30u], key, sizeof key) == 0);
    check("search record gate", peek32(found + 0x50u) == 0u);
    check("found record slots", peek32(found + 0x40u) == 3u && peek32(found + 0x44u) == 0u &&
        peek32(found + 0x48u) == 1u && peek32(found + 0x4cu) == 0u); /* open/open, filled/filled */
    check("found record xnaddr", guest[found + 0x0cu] == 10u && guest[found + 0x0fu] == 1u &&
        guest[found + 0x10u] == 10u && guest[found + 0x16u] == 0x00u && guest[found + 0x17u] == 0x50u);
    check("packed integer attribute", peek32(found + 0x54u) == 7u && peek32(found + 0x58u) == 0u);
    check("packed wide string attribute",
        memcmp(&guest[found + 0x54u + 24u], "D\0" "2\0" "\0\0", 6u) == 0);
    check("packed blob attribute", memcmp(&guest[found + 0x54u + 386u], "BLOB", 4u) == 0);
    close_task(find_task);

    /* Search (Quick Match / OptiMatch) returns the other players' sessions. */
    build_search_specs();
    check("search results length", call(thunk_search_len,
        (const uint32_t[]){25u, 27u, SPECS}, 3u) == 0x99e0u);
    const uint32_t search_args[7] = {1u, 25u, 7u, ATTRIBUTES, 0x99e0u, 0u, TASK_OUT};
    check("search returns S_OK", call(thunk_search, search_args, 7u) == 0u);
    const uint32_t search_task = peek32(TASK_OUT);
    check("search task", search_task != 0u && search_task != 0xffffffffu);
    check("search completes", wait_task(search_task) == TASK_SUCCESS);
    check("search results", call(thunk_search_results,
        (const uint32_t[]){search_task, RESULT_ARRAY, COUNT_OUT}, 3u) == 0u && peek32(COUNT_OUT) == 2u);
    const uint32_t array = peek32(RESULT_ARRAY);
    const uint32_t first = peek32(array), second = peek32(array + 4u);
    check("search records differ", first != second && peek32(first + 0x50u) == 0u && peek32(second + 0x50u) == 0u);
    check("search xnaddr is not loopback", guest[first + 0x0cu] == 10u && guest[first + 0x0fu] != 127u);
    check("parse copies the attributes", call(thunk_search_parse,
        (const uint32_t[]){first, peek32(first + 0x50u), 0u, DEST}, 4u) == 0u &&
        memcmp(&guest[DEST], &guest[first + 0x54u], RECOMP_LIVE_ATTRIBUTES_BYTES) == 0);
    close_task(search_task);

    /* A host's attributes are untrusted text: an unterminated 34-byte wide
       field gets its last unit cleared before the game parses the record. */
    corrupt_inner = presence_inner;
    corrupt_backend = *presence_inner;
    corrupt_backend.results = corrupting_results;
    recomp_live_backend_set(&corrupt_backend);
    check("a hostile search returns S_OK", call(thunk_search, search_args, 7u) == 0u);
    const uint32_t hostile_search = peek32(TASK_OUT);
    check("the hostile search completes", wait_task(hostile_search) == TASK_SUCCESS);
    check("its records", call(thunk_search_results,
        (const uint32_t[]){hostile_search, RESULT_ARRAY, COUNT_OUT}, 3u) == 0u && peek32(COUNT_OUT) == 2u);
    const uint32_t hostile_record = peek32(peek32(RESULT_ARRAY));
    check("a hostile wide string is terminated", guest[hostile_record + 0x54u + 24u + 32u] == 0u &&
        guest[hostile_record + 0x54u + 24u + 33u] == 0u && guest[hostile_record + 0x54u + 24u] == 0x41u);
    close_task(hostile_search);
    recomp_live_backend_set(&presence_backend);

    /* Update and delete the session we created. */
    const uint32_t update_args[10] = {peek32(KID_OUT), peek32(KID_OUT + 4u), 2u, 2u, 0u, 0u,
        27u, ATTRIBUTES, 0u, TASK_OUT};
    check("session update returns S_OK", call(thunk_session_update, update_args, 10u) == 0u);
    const uint32_t update_task = peek32(TASK_OUT);
    check("session update completes", wait_task(update_task) == TASK_SUCCESS);

    /* Rollback safety for task handles (the mid-fight 3rd-player join bug):
       a host keeps its completed session-update handle open across the fight
       (g_online_host_task). When a joiner triggers online_session_update_settings
       on a speculative rollback frame, the game closes the old handle and starts
       a new update. A rewind restores the old handle in guest RAM, so the old
       handle must stay pollable and the hidden replay must reclaim the
       speculative update instead of leaking it and sending a duplicate request. */
    session_update_inner = presence_inner;
    RecompLiveBackend rb_backend = *presence_inner;
    rb_backend.session_update = counting_session_update;
    recomp_live_backend_set(&rb_backend);
    session_update_calls = 0u;

    stub_rollback_active = true;
    stub_rollback_hidden = false;
    stub_rollback_frame = 2149u; /* frame 2148 executing */
    close_task(update_task);
    check("speculative session update starts", call(thunk_session_update, update_args, 10u) == 0u);
    const uint32_t spec_update = peek32(TASK_OUT);
    check("speculative session update hits backend once", spec_update != 0u && spec_update != update_task &&
        session_update_calls == 1u);

    /* Rollback rewinds to frame 2145 (first replayed guest frame sees 2146):
       guest RAM restores update_task and forgets spec_update. */
    recomp_live_xapi_rollback_rewind(2146u);
    stub_rollback_hidden = true;
    stub_rollback_frame = 2146u;
    check("rewound host task stays valid after speculative close",
        call1(thunk_task_continue, update_task) == TASK_SUCCESS);
    check("orphaned speculative task is hidden before its frame replays",
        call1(thunk_task_continue, spec_update) == E_INVALIDARG);

    /* Hidden replay reaches frame 2148 (frame 2149): closes update_task again
       and reclaims spec_update without sending a second backend request. */
    stub_rollback_frame = 2149u;
    close_task(update_task);
    poke32(TASK_OUT, 0u);
    check("hidden replay session update returns S_OK", call(thunk_session_update, update_args, 10u) == 0u);
    check("hidden replay reclaims speculative handle without duplicate request",
        peek32(TASK_OUT) == spec_update && session_update_calls == 1u);

    /* A 1-frame rewind back to frame 2148 (same frame number 2149): must also
       resurrect update_task and let replay reclaim spec_update. */
    recomp_live_xapi_rollback_rewind(2149u);
    check("1-frame rewind resurrects host task",
        call1(thunk_task_continue, update_task) == TASK_SUCCESS);
    close_task(update_task);
    poke32(TASK_OUT, 0u);
    check("1-frame rewind replay reclaims speculative handle",
        call(thunk_session_update, update_args, 10u) == 0u && peek32(TASK_OUT) == spec_update &&
        session_update_calls == 1u);

    /* If hidden replay carries a changed payload (different slot counts), do
       not reuse the stale speculative task: send a fresh update instead, and
       reap the unclaimed speculative handle when the frontier advances. */
    recomp_live_xapi_rollback_rewind(2149u);
    const uint32_t changed_update_args[10] = {peek32(KID_OUT), peek32(KID_OUT + 4u), 3u, 1u, 0u, 0u,
        27u, ATTRIBUTES, 0u, TASK_OUT};
    close_task(update_task);
    poke32(TASK_OUT, 0u);
    check("changed-payload replay sends fresh session update",
        call(thunk_session_update, changed_update_args, 10u) == 0u &&
        peek32(TASK_OUT) != 0u && peek32(TASK_OUT) != spec_update && session_update_calls == 2u);
    const uint32_t changed_update = peek32(TASK_OUT);

    /* Divergent replay: rewind before frame 2148, then advance to frontier
       frame 2149 (frame 2150, visible) without re-triggering the update.
       update_task stays alive and both unclaimed speculative tasks are reaped. */
    recomp_live_xapi_rollback_rewind(2146u);
    stub_rollback_hidden = false;
    stub_rollback_frame = 2150u;
    recomp_live_pump(0u);
    check("divergent replay keeps original host task alive",
        call1(thunk_task_continue, update_task) == TASK_SUCCESS);
    check("divergent replay reaps unclaimed speculative tasks",
        call1(thunk_task_continue, spec_update) == E_INVALIDARG &&
        call1(thunk_task_continue, changed_update) == E_INVALIDARG);

    /* Now close update_task and start a real update on frame 2150, then run
       past RECOMP_ROLLBACK_WINDOW and end rollback: deferred closes must be
       reaped without exhausting the 16-slot task table across >16 updates. */
    uint32_t rolling_task = update_task;
    for (uint32_t step = 0u; step < 20u; ++step) {
        stub_rollback_frame = 2151u + step;
        stub_rollback_hidden = false;
        close_task(rolling_task);
        check("rolling mid-fight update succeeds", call(thunk_session_update, update_args, 10u) == 0u);
        rolling_task = peek32(TASK_OUT);
        check("rolling mid-fight update completes", wait_task(rolling_task) == TASK_SUCCESS);
        recomp_live_pump(0u);
    }
    close_task(rolling_task);
    stub_rollback_active = false;
    stub_rollback_hidden = false;
    stub_rollback_frame = 0u;
    recomp_live_pump(0u);
    check("deferred close is reaped once rollback ends",
        call1(thunk_task_continue, rolling_task) == E_INVALIDARG);
    recomp_live_backend_set(&presence_backend);

    const uint32_t delete_args[4] = {peek32(KID_OUT), peek32(KID_OUT + 4u), 0u, TASK_OUT};
    check("session delete returns S_OK", call(thunk_session_delete, delete_args, 4u) == 0u);
    const uint32_t delete_task = peek32(TASK_OUT);
    check("session delete completes", wait_task(delete_task) == TASK_SUCCESS);
    close_task(delete_task);

    /* --- friends: a list with one friend and one invite --- */
    check("friends startup returns an HRESULT", call2(thunk_friends_startup, 0u, TASK_OUT) == 0u);
    const uint32_t friends_start = peek32(TASK_OUT);
    check("friends startup goes idle", wait_task(friends_start) == TASK_IDLE);
    close_task(friends_start);
    check("friends enumerate returns an HRESULT", call(thunk_friends_enumerate,
        (const uint32_t[]){0u, 0u, TASK_OUT}, 3u) == 0u);
    const uint32_t enumerate_task = peek32(TASK_OUT);
    check("friends enumerate has results", wait_task(enumerate_task) == TASK_RESULTS);
    check("friends list", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u);
    const uint32_t ann = FRIENDS, bob = FRIENDS + 0x56u, cara = FRIENDS + 0xacu;
    uint64_t ann_xuid, bob_xuid;
    memcpy(&ann_xuid, &guest[ann], sizeof ann_xuid);
    memcpy(&bob_xuid, &guest[bob], sizeof bob_xuid);
    check("friend gamertag", strcmp((const char *)&guest[ann + 0x0cu], "Ann") == 0);
    /* The game's own bits: 1 online, 2 playing, 0x10 joinable (friend_ui_state
       turns 0x10 into its UI joinable bit, gated on no received invite). */
    check("friend online playing and joinable", peek32(ann + 0x1cu) == 0x00000013u);
    /* Presence[0] must equal g_presence_state_blob (0x7bfdf0), which the XBE
       data section initializes to 1. */
    check("friend presence", guest[ann + 0x34u] == 2u && guest[ann + 0x35u] == 1u);
    check("friend xuid", ann_xuid == 0x0009000000a1b2c3ull && bob_xuid == 0x0009000000a1b2c4ull);
    check("friend request flag", (peek32(bob + 0x1cu) & 0x80000000u) != 0u);
    check("request-only friend has no presence", guest[bob + 0x34u] == 0u);
    corrupt_inner = presence_inner;
    corrupt_backend = *presence_inner;
    corrupt_backend.friends = inflating_friends;
    recomp_live_backend_set(&corrupt_backend);
    check("an inflated friend count is clamped to the game's array", call(thunk_friends_latest,
        (const uint32_t[]){0u, 2u, FRIENDS}, 3u) == 2u);
    recomp_live_backend_set(&presence_backend);
    const uint8_t invite_kid[8] = {0x44u, 0x32u, 0x49u, 0x4eu, 0x56u, 0x01u, 0x03u, 0x02u};
    check("friend invite kid", memcmp(&guest[cara + 0x28u], invite_kid, sizeof invite_kid) == 0);
    check("friend received invite", peek32(cara + 0x1cu) == 0x08000001u);
    check("friend title", peek32(cara + 0x30u) == 0x54430006u);

    /* The task stays open for the whole session, so the list has to refresh
       while the game polls it: a friend's state never gets a second
       XOnlineFriendsGetLatest otherwise. */
    refresh_inner = presence_inner;
    refresh_backend = *refresh_inner;
    refresh_backend.friends_enumerate = counting_friends_enumerate;
    refresh_backend.friends = toggling_friends;
    refresh_backend.poll = refresh_poll;
    refresh_queries = 0u;
    recomp_live_backend_set(&refresh_backend);
    recomp_live_pump(10000u);
    check("pumping the clock alone asks nothing", refresh_queries == 0u);
    check("the open friend list asks again after a period", wait_task(enumerate_task) == TASK_RUNNING &&
        refresh_queries == 1u);
    check("the refreshed list is a result", wait_task(enumerate_task) == TASK_RESULTS);
    check("the game reads the refreshed flags", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u && (peek32(FRIENDS + 0x1cu) & 0x10u) == 0u);
    recomp_live_pump(19999u);
    /* Between queries the task keeps answering with the list it holds, so a
       change the backend learns by PUSH reaches the game at once. */
    check("no query inside the refresh period, and the list is still a result",
        wait_task(enumerate_task) == TASK_RESULTS && refresh_queries == 1u);
    recomp_live_pump(20000u);
    check("the next period asks again", wait_task(enumerate_task) == TASK_RUNNING && refresh_queries == 2u);
    check("the next refreshed list arrives", wait_task(enumerate_task) == TASK_RESULTS &&
        call(thunk_friends_latest, (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u &&
        (peek32(FRIENDS + 0x1cu) & 0x10u) != 0u);
    /* A refresh that fails after a list was handed over keeps the list. */
    refresh_fails = true;
    recomp_live_pump(30000u);
    check("a later refresh asks", wait_task(enumerate_task) == TASK_RUNNING && refresh_queries == 3u);
    check("a failed later refresh keeps the list", wait_task(enumerate_task) == TASK_RESULTS);
    refresh_fails = false;
    recomp_live_pump(40000u);
    check("the period after a failed refresh asks again", wait_task(enumerate_task) == TASK_RUNNING &&
        refresh_queries == 4u);
    check("and that list arrives", wait_task(enumerate_task) == TASK_RESULTS);

    check("friends finish", call1(thunk_friends_finish, enumerate_task) == 0u &&
        wait_task(enumerate_task) == TASK_SUCCESS);
    close_task(enumerate_task);

    /* A first load that fails has no list to keep, so the caller sees it. */
    refresh_fails = true;
    check("a second friends enumerate starts", call(thunk_friends_enumerate,
        (const uint32_t[]){0u, 0u, TASK_OUT}, 3u) == 0u);
    const uint32_t failing_task = peek32(TASK_OUT);
    check("a failed first load is the caller's to see", wait_task(failing_task) == 0x80004005u);
    /* The failure settles the task: later polls keep it and send nothing, even
       after the refresh period has passed. */
    const unsigned failed_queries = refresh_queries;
    recomp_live_pump(60000u);
    check("a failed first load stays failed", wait_task(failing_task) == 0x80004005u);
    recomp_live_pump(80000u);
    check("and stays failed after a period", wait_task(failing_task) == 0x80004005u &&
        wait_task(failing_task) == 0x80004005u);
    check("a failed first load asks nothing more", refresh_queries == failed_queries);
    close_task(failing_task);
    refresh_fails = false;
    recomp_live_backend_set(&presence_backend);

    /* Friend operations no scripted run has reached. */
    poke32(FRIEND_RECORD, peek32(ann));
    poke32(FRIEND_RECORD + 4u, peek32(ann + 4u));
    check("friend request sent", call(thunk_friends_request,
        (const uint32_t[]){0u, peek32(ann), peek32(ann + 4u), 0u}, 4u) == 0u);
    recomp_live_pump(1000u);
    check("friend request visible", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u &&
        (peek32(FRIENDS + 0x1cu) & 0x40000000u) != 0u);
    poke32(FRIEND_RECORD, peek32(bob));
    poke32(FRIEND_RECORD + 4u, peek32(bob + 4u));
    check("friend request answered", call(thunk_friends_answer_request,
        (const uint32_t[]){0u, FRIEND_RECORD, 1u}, 3u) == 0u);
    recomp_live_pump(1000u);
    check("answer clears the request", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u &&
        (peek32(FRIENDS + 0x56u + 0x1cu) & 0x80000000u) == 0u);

    poke32(FRIEND_RECORD, peek32(ann));
    poke32(FRIEND_RECORD + 4u, peek32(ann + 4u));
    check("game invite", call(thunk_friends_invite,
        (const uint32_t[]){0u, 0x11223344u, 0x55667788u, 1u, FRIEND_RECORD}, 5u) == 0u);
    recomp_live_pump(1000u);
    check("invite flag and kid", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u &&
        (peek32(FRIENDS + 0x1cu) & 0x04000000u) != 0u &&
        peek32(FRIENDS + 0x28u) == 0x11223344u && peek32(FRIENDS + 0x2cu) == 0x55667788u);
    check("revoke invite", call(thunk_friends_revoke,
        (const uint32_t[]){0u, 0x11223344u, 0x55667788u, 1u, FRIEND_RECORD}, 5u) == 0u);
    recomp_live_pump(1000u);
    check("invite revoked", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 3u &&
        (peek32(FRIENDS + 0x1cu) & 0x04000000u) == 0u);
    check("answer game invite", call(thunk_friends_answer_invite,
        (const uint32_t[]){0u, FRIEND_RECORD, 1u}, 3u) == 0u);
    recomp_live_pump(1000u);
    check("join game", call2(thunk_friends_join, 0u, FRIEND_RECORD) == 0u);

    /* Hidden rollback rerun frames must not resend detached friend/invite mutations. */
    RecompLiveBackend counting_backend = *presence_inner;
    counting_backend.friend_request = counting_friend_request;
    counting_backend.friend_answer = counting_friend_answer;
    counting_backend.friend_remove = counting_friend_remove;
    counting_backend.game_invite = counting_game_invite;
    counting_backend.revoke_invite = counting_revoke_invite;
    counting_backend.answer_invite = counting_answer_invite;
    recomp_live_backend_set(&counting_backend);
    detached_mutations = 0u;
    stub_rollback_active = true;
    stub_rollback_hidden = true;
    check("hidden friend request returns S_OK", call(thunk_friends_request,
        (const uint32_t[]){0u, peek32(ann), peek32(ann + 4u), 0u}, 4u) == 0u);
    check("hidden friend answer returns S_OK", call(thunk_friends_answer_request,
        (const uint32_t[]){0u, FRIEND_RECORD, 1u}, 3u) == 0u);
    check("hidden friend remove returns S_OK", call2(thunk_friends_remove, 0u, FRIEND_RECORD) == 0u);
    check("hidden game invite returns S_OK", call(thunk_friends_invite,
        (const uint32_t[]){0u, 0x11223344u, 0x55667788u, 1u, FRIEND_RECORD}, 5u) == 0u);
    check("hidden revoke invite returns S_OK", call(thunk_friends_revoke,
        (const uint32_t[]){0u, 0x11223344u, 0x55667788u, 1u, FRIEND_RECORD}, 5u) == 0u);
    check("hidden answer invite returns S_OK", call(thunk_friends_answer_invite,
        (const uint32_t[]){0u, FRIEND_RECORD, 1u}, 3u) == 0u);
    check("hidden rerun suppresses all 6 detached mutations", detached_mutations == 0u);
    stub_rollback_hidden = false;
    check("visible rollback frame sends friend request", call(thunk_friends_request,
        (const uint32_t[]){0u, peek32(ann), peek32(ann + 4u), 0u}, 4u) == 0u && detached_mutations == 1u);
    stub_rollback_active = false;
    recomp_live_backend_set(&presence_backend);

    /* The accepted invite the matchmaker pushed for the local player. */
    poke32(FRIEND_RECORD, peek32(cara));
    poke32(FRIEND_RECORD + 4u, peek32(cara + 4u));
    check("accept the pushed invite", call(thunk_friends_answer_invite,
        (const uint32_t[]){0u, FRIEND_RECORD, 1u}, 3u) == 0u);
    recomp_live_pump(1000u);
    memset(&guest[OUT], 0, 0x80u);
    check("accepted invite", call1(thunk_friends_accepted, FRIEND_RECORD) == 0u);
    uint64_t invite_from;
    memcpy(&invite_from, &guest[FRIEND_RECORD], sizeof invite_from);
    check("accepted invite is the player's", invite_from == 0x0009000000a1b2c5ull);
    /* The game joins through the record's session id and title, and requires
       presence data before it will use the same-title path. */
    check("accepted invite session id", memcmp(&guest[FRIEND_RECORD + 0x28u], invite_kid,
        sizeof invite_kid) == 0 && peek32(FRIEND_RECORD + 0x30u) == 0x54430006u);
    check("accepted invite presence", guest[FRIEND_RECORD + 0x34u] == 2u &&
        guest[FRIEND_RECORD + 0x35u] == 1u);

    memset(&guest[TAG_OUT], 0xff, 0x40u);
    check("title name", call(thunk_friends_title_name,
        (const uint32_t[]){0x54430006u, 0u, 64u, TAG_OUT}, 4u) == 0u);
    check("title name is the game's title", wide_equals(TAG_OUT, "DEAD OR ALIVE ULTIMATE"));
    memset(&guest[TAG_OUT], 0xff, 0x40u);
    check("title name is truncated to the count", call(thunk_friends_title_name,
        (const uint32_t[]){0x54430006u, 1u, 5u, TAG_OUT}, 4u) == 0u && wide_equals(TAG_OUT, "DEAD"));
    memset(&guest[TAG_OUT], 0xff, 0x40u);
    check("unknown title has no name", call(thunk_friends_title_name,
        (const uint32_t[]){0x41550003u, 0u, 64u, TAG_OUT}, 4u) == 0u && peek16(TAG_OUT) == 0u);
    check("same title", call1(thunk_same_title, 0x54430006u) == 1u);
    check("other title is not the same", call1(thunk_same_title, 0x41550003u) == 0u);

    /* Remove the last friend. */
    poke32(FRIEND_RECORD, peek32(cara));
    poke32(FRIEND_RECORD + 4u, peek32(cara + 4u));
    check("friend removed", call2(thunk_friends_remove, 0u, FRIEND_RECORD) == 0u);
    recomp_live_pump(1000u);
    check("friend list shrinks", call(thunk_friends_latest,
        (const uint32_t[]){0u, 100u, FRIENDS}, 3u) == 2u);

    /* --- stats: write, read back with the pseudo ids, then the leaderboard ---
       The write record is the game's: board at +0xc, count +0x10, array +0x14.
       The score pseudo id (-2 = 0xfffe) is a real stored value; the gamertag
       (-3 = 0xfffd) is a wide-string pointer and the shim must not forward it. */
    set_stat_record(REQUEST, local_xuid, 1u, 3u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES + 0x00u, 1u, 2u, 42);
    set_stat_entry(STAT_ENTRIES + 0x10u, 2u, 2u, 3);
    set_stat_entry(STAT_ENTRIES + 0x20u, 0xfffeu, 2u, 99);
    const uint32_t write_args[4] = {1u, REQUEST, 0u, TASK_OUT};
    check("stat write starts", call(thunk_stat_write, write_args, 4u) == 0u);
    const uint32_t write_task = peek32(TASK_OUT);
    check("stat write task", write_task != 0u && write_task != 0xffffffffu);
    check("stat write completes", wait_task(write_task) == TASK_SUCCESS);
    close_task(write_task);

    /* The read record asks for the group's ids: two stored stats, then the
       gamertag, the score and the rank pseudo ids the library synthesizes from
       the row and board. */
    set_stat_record(REQUEST, local_xuid, 1u, 5u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES + 0x00u, 1u, 0u, 0);
    set_stat_entry(STAT_ENTRIES + 0x10u, 2u, 0u, 0);
    set_stat_entry(STAT_ENTRIES + 0x20u, 0xfffdu, 4u, 0);
    set_stat_entry(STAT_ENTRIES + 0x30u, 0xfffeu, 2u, 0);
    set_stat_entry(STAT_ENTRIES + 0x40u, 0xffffu, 0u, 0);
    const uint32_t read_args[4] = {1u, REQUEST, 0u, TASK_OUT};
    check("stat read starts", call(thunk_stat_read, read_args, 4u) == 0u);
    const uint32_t read_task = peek32(TASK_OUT);
    check("stat read completes", wait_task(read_task) == TASK_SUCCESS);
    check("stat read result", call(thunk_stat_read_result,
        (const uint32_t[]){read_task, 1u, REQUEST, 128u, TAG_OUT}, 5u) == 0u);
    check("stat values come back", peek16(STAT_ENTRIES) == 1u && peek32(STAT_ENTRIES + 4u) == 2u &&
        peek32(STAT_ENTRIES + 8u) == 42u && peek16(STAT_ENTRIES + 0x10u) == 2u &&
        peek32(STAT_ENTRIES + 0x18u) == 3u);
    check("stat read score pseudo", peek16(STAT_ENTRIES + 0x30u) == 0xfffeu &&
        peek32(STAT_ENTRIES + 0x34u) == 2u && peek32(STAT_ENTRIES + 0x38u) == 99u &&
        peek32(STAT_ENTRIES + 0x3cu) == 0u);
    check("stat read gamertag pseudo", peek32(STAT_ENTRIES + 0x24u) == 4u &&
        peek32(STAT_ENTRIES + 0x28u) == TAG_OUT &&
        memcmp(&guest[TAG_OUT], "L\0o\0c\0a\0l\0P\0l\0a\0y\0e\0r\0", 22u) == 0 &&
        peek16(TAG_OUT + 22u) == 0u);
    check("stat read rank pseudo", peek32(STAT_ENTRIES + 0x44u) == 1u &&
        peek32(STAT_ENTRIES + 0x48u) == 1u && peek32(STAT_ENTRIES + 0x4cu) == 0u);
    close_task(read_task);

    /* A stat the row has no value for reads as no data, not as zero. The game
       pre-fills every entry's type from its group before a read
       (ranking_stat_entries_init 0x294510), so an entry the service left alone
       would look like a real 0; the retail service echoed the id with type 0 and
       the shim does the same. */
    set_stat_record(REQUEST, local_xuid, 1u, 2u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES + 0x00u, 1u, 1u, 0);      /* pre-filled type and value, as the game does */
    set_stat_entry(STAT_ENTRIES + 0x10u, 0x7fffu, 1u, 7); /* an id the row never stored */
    check("stat read with an absent stat starts", call(thunk_stat_read, read_args, 4u) == 0u);
    const uint32_t absent_task = peek32(TASK_OUT);
    check("the stat read with an absent stat completes", wait_task(absent_task) == TASK_SUCCESS);
    check("its result", call(thunk_stat_read_result,
        (const uint32_t[]){absent_task, 1u, REQUEST, 128u, TAG_OUT}, 5u) == 0u);
    check("a stored stat is data", peek16(STAT_ENTRIES) == 1u && peek32(STAT_ENTRIES + 4u) == 2u &&
        peek32(STAT_ENTRIES + 8u) == 42u);
    check("an absent stat is no data", peek16(STAT_ENTRIES + 0x10u) == 0x7fffu &&
        peek32(STAT_ENTRIES + 0x14u) == 0u && peek32(STAT_ENTRIES + 0x18u) == 0u);
    close_task(absent_task);

    /* A host's stat row with an unusable type is zeroed, never a NULL string
       pointer the game would read. */
    set_stat_record(REQUEST, local_xuid, 1u, 1u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES, 1u, 0u, 0);
    corrupt_inner = presence_inner;
    corrupt_backend = *presence_inner;
    corrupt_backend.stat_results = corrupting_stats;
    recomp_live_backend_set(&corrupt_backend);
    check("a hostile stat read starts", call(thunk_stat_read, read_args, 4u) == 0u);
    const uint32_t hostile_read = peek32(TASK_OUT);
    check("the hostile stat read completes", wait_task(hostile_read) == TASK_SUCCESS);
    check("its result", call(thunk_stat_read_result,
        (const uint32_t[]){hostile_read, 1u, REQUEST, 128u, TAG_OUT}, 5u) == 0u);
    check("an unknown stat type is zeroed", peek16(STAT_ENTRIES) == 1u && peek32(STAT_ENTRIES + 4u) == 0u &&
        peek32(STAT_ENTRIES + 8u) == 0u);
    close_task(hostile_read);
    recomp_live_backend_set(&presence_backend);

    /* Two records in one call: the shim batches them into one backend read and
       gives each row its own 32-byte slot in the text buffer (the game's
       count * XONLINE_GAMERTAG_SIZE allocation). */
    set_stat_record(REQUEST, local_xuid, 1u, 2u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES + 0x00u, 1u, 0u, 0);
    set_stat_entry(STAT_ENTRIES + 0x10u, 0xfffdu, 4u, 0);
    set_stat_record(REQUEST2, 0x0009000000a1b2c3ull, 1u, 2u, STAT_ENTRIES2);
    set_stat_entry(STAT_ENTRIES2 + 0x00u, 1u, 0u, 0);
    set_stat_entry(STAT_ENTRIES2 + 0x10u, 0xfffdu, 4u, 0);
    check("stat read pair starts", call(thunk_stat_read,
        (const uint32_t[]){2u, REQUEST, 0u, TASK_OUT}, 4u) == 0u);
    const uint32_t pair_task = peek32(TASK_OUT);
    check("stat read pair completes", wait_task(pair_task) == TASK_SUCCESS);
    check("stat read pair result", call(thunk_stat_read_result,
        (const uint32_t[]){pair_task, 2u, REQUEST, 128u, TAG_OUT}, 5u) == 0u);
    check("stat read pair values", peek32(STAT_ENTRIES + 8u) == 42u && peek32(STAT_ENTRIES2 + 8u) == 25u);
    check("stat read pair tags", peek32(STAT_ENTRIES + 0x18u) == TAG_OUT &&
        peek32(STAT_ENTRIES2 + 0x18u) == TAG_OUT + 32u &&
        memcmp(&guest[TAG_OUT + 32u], "A\0n\0n\0", 6u) == 0);
    close_task(pair_task);

    /* The logon profile read names the local player on six boards in one
       XOnlineStatRead (online_start_stat_read_alt 0x2a3740 with the pairs at
       0xf19240: groups 43, 9, 12, 13, 14 and 11). The shim sends one request
       per board, so a call that names six boards needs six, and each reply
       must fill only the records that named its board. With four request
       slots this read failed outright, and a read of up to four boards gave
       every record the last board's row, so grade points read back as 0. */
    {
        const uint32_t profile_boards[6] = {43u, 9u, 12u, 13u, 14u, 11u};
        for (unsigned i = 0u; i < 6u; ++i) {
            set_stat_record(REQUEST, local_xuid, profile_boards[i], 2u, STAT_ENTRIES);
            set_stat_entry(STAT_ENTRIES, 1u, 1u, (int64_t)(100u + i));
            set_stat_entry(STAT_ENTRIES + 0x10u, 0xfffeu, 2u, (int64_t)(1000u + i));
            check("profile stat write starts", call(thunk_stat_write,
                (const uint32_t[]){1u, REQUEST, 0u, TASK_OUT}, 4u) == 0u);
            const uint32_t profile_write = peek32(TASK_OUT);
            check("profile stat write completes", wait_task(profile_write) == TASK_SUCCESS);
            close_task(profile_write);
        }
        for (unsigned i = 0u; i < 6u; ++i) {
            set_stat_record(MULTI_RECORDS + i * 0x18u, local_xuid, profile_boards[i], 2u,
                MULTI_ENTRIES + i * 0x20u);
            set_stat_entry(MULTI_ENTRIES + i * 0x20u, 1u, 0u, 0);
            set_stat_entry(MULTI_ENTRIES + i * 0x20u + 0x10u, 0xfffeu, 2u, 0);
        }
        check("profile read starts", call(thunk_stat_read,
            (const uint32_t[]){6u, MULTI_RECORDS, 0u, TASK_OUT}, 4u) == 0u);
        const uint32_t profile_read = peek32(TASK_OUT);
        check("profile read completes", wait_task(profile_read) == TASK_SUCCESS);
        check("profile read result", call(thunk_stat_read_result,
            (const uint32_t[]){profile_read, 6u, MULTI_RECORDS, 128u, TAG_OUT}, 5u) == 0u);
        bool boards_ok = true;
        for (unsigned i = 0u; i < 6u; ++i) {
            const uint32_t entry = MULTI_ENTRIES + i * 0x20u;
            boards_ok = boards_ok && peek16(entry) == 1u && peek32(entry + 4u) == 1u &&
                peek32(entry + 8u) == 100u + i && peek16(entry + 0x10u) == 0xfffeu &&
                peek32(entry + 0x14u) == 2u && peek64(entry + 0x18u) == 1000u + i;
        }
        check("each board keeps its own row", boards_ok);
        close_task(profile_read);
    }

    /* A profile save writes one record per stat block the player slot holds,
       twelve at most (online_write_stats 0x2a37a0), in one XOnlineStatWrite;
       with four request slots the last eight were dropped. */
    {
        enum { BLOCKS = 12 };
        for (unsigned i = 0u; i < BLOCKS; ++i) {
            set_stat_record(MULTI_RECORDS + i * 0x18u, local_xuid, 20u + i, 2u, MULTI_ENTRIES + i * 0x20u);
            set_stat_entry(MULTI_ENTRIES + i * 0x20u, 1u, 1u, (int64_t)(200u + i));
            set_stat_entry(MULTI_ENTRIES + i * 0x20u + 0x10u, 0xfffeu, 2u, (int64_t)(2000u + i));
        }
        check("twelve-block write starts", call(thunk_stat_write,
            (const uint32_t[]){BLOCKS, MULTI_RECORDS, 0u, TASK_OUT}, 4u) == 0u);
        const uint32_t blocks_write = peek32(TASK_OUT);
        check("twelve-block write completes", wait_task(blocks_write) == TASK_SUCCESS);
        close_task(blocks_write);
        /* Read each block back on its own, so only the write decides the result. */
        bool blocks_ok = true;
        for (unsigned i = 0u; i < BLOCKS; ++i) {
            const uint32_t record = MULTI_RECORDS + i * 0x18u, entry = MULTI_ENTRIES + i * 0x20u;
            set_stat_entry(entry, 1u, 0u, 0);
            set_stat_entry(entry + 0x10u, 0xfffeu, 2u, 0);
            if (call(thunk_stat_read, (const uint32_t[]){1u, record, 0u, TASK_OUT}, 4u) != 0u) {
                blocks_ok = false;
                continue;
            }
            const uint32_t block_read = peek32(TASK_OUT);
            blocks_ok = blocks_ok && wait_task(block_read) == TASK_SUCCESS &&
                call(thunk_stat_read_result, (const uint32_t[]){block_read, 1u, record, 128u, TAG_OUT}, 5u) == 0u &&
                peek32(entry + 8u) == 200u + i && peek64(entry + 0x18u) == 2000u + i;
            close_task(block_read);
        }
        check("every block is written", blocks_ok);
    }

    /* A read of more boards than a task holds fails, and the request it had
       already started for the overflow board is released with the rest. */
    {
        enum { BOARDS = 17 }; /* one past the 16 requests a task holds */
        for (unsigned i = 0u; i < BOARDS; ++i) {
            set_stat_record(MULTI_RECORDS + i * 0x18u, local_xuid, 50u + i, 1u, MULTI_ENTRIES + i * 0x20u);
            set_stat_entry(MULTI_ENTRIES + i * 0x20u, 1u, 0u, 0);
        }
        leak_backend = presence_backend;
        leak_backend.stat_read = leak_stat_read;
        leak_backend.release = leak_release;
        recomp_live_backend_set(&leak_backend);
        stat_reads_started = requests_released = 0u;
        check("a read of seventeen boards fails", call(thunk_stat_read,
            (const uint32_t[]){BOARDS, MULTI_RECORDS, 0u, TASK_OUT}, 4u) != 0u);
        check("no request is left open", stat_reads_started == BOARDS && requests_released == BOARDS);
        recomp_live_backend_set(&presence_backend);
    }

    /* Board 1's RANKINGS group: ids 0..1, gamertag, score, rank. The shim must
       fill the requested ids (not the backend row's own order), leave the
       struct's dwRank slot at +8 zero as the retail parser does, and put the
       rank in the -1 entry. */
    const uint32_t stat_ids = 0x4300u;
    const uint16_t group_ids[5] = {1u, 2u, 0xfffdu, 0xfffeu, 0xffffu};
    memcpy(&guest[stat_ids], group_ids, sizeof group_ids);
    const uint32_t leader_args[8] = {0u, 1u, 4u, 1u, 5u, stat_ids, 0u, TASK_OUT};
    check("leaderboard starts", call(thunk_leader, leader_args, 8u) == 0u);
    const uint32_t leader_task = peek32(TASK_OUT);
    check("leaderboard task", leader_task != 0u && leader_task != 0xffffffffu);
    check("leaderboard completes", wait_task(leader_task) == TASK_SUCCESS);
    const uint32_t leader_results[9] = {leader_task, 4u, LEADER_ROWS, 20u, LEADER_STATS,
        BOARD_OUT, ROWS_OUT, 128u, TAG_OUT};
    check("leaderboard results", call(thunk_leader_results, leader_results, 9u) == 0u);
    check("leaderboard board and count", peek32(BOARD_OUT) == 1u && peek32(ROWS_OUT) == 4u);
    check("leaderboard first row is the local player",
        peek32(LEADER_ROWS) == (uint32_t)local_xuid && peek32(LEADER_ROWS + 4u) == (uint32_t)(local_xuid >> 32));
    check("leaderboard dwRank slot stays zero", peek32(LEADER_ROWS + 0x08u) == 0u);
    check("leaderboard gamertag", memcmp(&guest[LEADER_ROWS + 0x0cu], "L\0o\0c\0a\0l\0", 10u) == 0);
    {
        /* Past the tag's NUL, the 16-unit field holds nothing of the host's stack. */
        unsigned unit = 0u;
        while (unit < 16u && peek16(LEADER_ROWS + 0x0cu + 2u * unit) != 0u) ++unit;
        bool zero = unit < 16u;
        for (; unit < 16u; ++unit) zero = zero && peek16(LEADER_ROWS + 0x0cu + 2u * unit) == 0u;
        check("leaderboard gamertag tail is zero", zero);
    }
    check("leaderboard stat", peek16(LEADER_STATS) == 1u && peek32(LEADER_STATS + 4u) == 2u &&
        peek32(LEADER_STATS + 8u) == 42u);
    check("leaderboard score pseudo", peek16(LEADER_STATS + 0x30u) == 0xfffeu &&
        peek32(LEADER_STATS + 0x34u) == 2u && peek32(LEADER_STATS + 0x38u) == 99u);
    check("leaderboard gamertag pseudo", peek32(LEADER_STATS + 0x24u) == 4u &&
        peek32(LEADER_STATS + 0x28u) == TAG_OUT &&
        memcmp(&guest[TAG_OUT], "L\0o\0c\0a\0l\0", 10u) == 0);
    check("leaderboard rank pseudo", peek32(LEADER_STATS + 0x44u) == 1u &&
        peek32(LEADER_STATS + 0x48u) == 1u);
    close_task(leader_task);

    /* --- group 7, the largest RANKINGS group (62 entries) round trips ---
       A write carries the group minus -1: ids 0..59, all int64, and the score
       -2, 61 entries. A read asks 62: ids 0..58, the gamertag -3, the score -2
       and the rank -1. The game sizes the entry buffer from
       g_ranking_stat_count 0xf1c944 (62 here) and the text buffer as the row
       count * 32 bytes; the shim must fill exactly the record's count and one
       32-byte tag per row. All values are above 2^32 so a truncated int64
       would show. */
    const int64_t group7_base = 0x100000000ll;
    const int64_t group7_score = 1234567890123ll;
    set_stat_record(REQUEST, local_xuid, 7u, 61u, GROUP7_STATS);
    for (uint16_t id = 0u; id < 60u; ++id)
        set_stat_entry(GROUP7_STATS + id * 16u, id, 2u, group7_base + id);
    set_stat_entry(GROUP7_STATS + 60u * 16u, 0xfffeu, 2u, group7_score);
    set_stat_entry(GROUP7_STATS + 61u * 16u, 0x7ffeu, 1u, 0); /* beyond the write's 61 */
    check("group 7 write starts",
        call(thunk_stat_write, (const uint32_t[]){1u, REQUEST, 0u, TASK_OUT}, 4u) == 0u);
    const uint32_t group7_write = peek32(TASK_OUT);
    check("group 7 write completes", wait_task(group7_write) == TASK_SUCCESS);
    close_task(group7_write);

    /* --- one upload's records. The game's upload context holds twelve
       (0xf0a738 + i*0x2ee8), and every record must reach the backend. A task
       used to hold four requests, so a longer call dropped the rest and still
       reported success. Each record is its own matchmaker STAT_WRITE (one
       board and one XUID), so read each board back on its own. --- */
    for (uint32_t i = 0u; i < 12u; ++i) {
        set_stat_record(UPLOAD_RECORDS + i * 0x18u, local_xuid, UPLOAD_BOARD + i, 1u,
            UPLOAD_ENTRIES + i * 16u);
        set_stat_entry(UPLOAD_ENTRIES + i * 16u, 1u, 2u, 100 + (int64_t)i);
    }
    check("a twelve-record stat write starts",
        call(thunk_stat_write, (const uint32_t[]){12u, UPLOAD_RECORDS, 0u, TASK_OUT}, 4u) == 0u);
    const uint32_t upload_task = peek32(TASK_OUT);
    check("the twelve-record stat write completes", wait_task(upload_task) == TASK_SUCCESS);
    close_task(upload_task);
    bool upload_ok = true;
    for (uint32_t i = 0u; i < 12u && upload_ok; ++i) {
        set_stat_record(REQUEST, local_xuid, UPLOAD_BOARD + i, 1u, STAT_ENTRIES);
        set_stat_entry(STAT_ENTRIES, 1u, 0u, 0);
        if (call(thunk_stat_read, read_args, 4u) != 0u) {
            upload_ok = false;
            break;
        }
        const uint32_t read = peek32(TASK_OUT);
        upload_ok = wait_task(read) == TASK_SUCCESS &&
            call(thunk_stat_read_result, (const uint32_t[]){read, 1u, REQUEST, 32u, TAG_OUT}, 5u) == 0u &&
            peek16(STAT_ENTRIES) == 1u && peek64(STAT_ENTRIES + 8u) == 100 + (int64_t)i;
        close_task(read);
    }
    check("all twelve records of the write landed", upload_ok);

    /* --- a refused record fails the task but does not cancel the records
       after it. The console library sent the whole call as one service request
       (xonline_stat_write_request 0x3a4d86) and the game reads one task result
       (online_stat_task_update 0x29f610), so the port uploads every record and
       reports the refusal once all of them have settled. --- */
    for (uint32_t i = 0u; i < 5u; ++i) {
        set_stat_record(UPLOAD_RECORDS + i * 0x18u, local_xuid, REFUSE_BOARD + i, 1u,
            UPLOAD_ENTRIES + i * 16u);
        set_stat_entry(UPLOAD_ENTRIES + i * 16u, 1u, 2u, 200 + (int64_t)i);
    }
    refuse_request = 0u;
    tail_request = 0u;
    refuse_polls = 0u;
    tail_polls = 0u;
    refuse_inner = presence_inner;
    refuse_backend = *presence_inner;
    refuse_backend.stat_write = refusing_stat_write;
    refuse_backend.poll = refusing_poll;
    recomp_live_backend_set(&refuse_backend);
    check("a stat write with one refused record starts",
        call(thunk_stat_write, (const uint32_t[]){5u, UPLOAD_RECORDS, 0u, TASK_OUT}, 4u) == 0u);
    const uint32_t refused_task = peek32(TASK_OUT);
    check("the refused record fails the task", wait_task(refused_task) == E_FAIL);
    check("the refused record and the ones after it were polled", refuse_polls != 0u && tail_polls != 0u);
    set_stat_record(REQUEST, local_xuid, REFUSE_BOARD + 4u, 1u, STAT_ENTRIES);
    set_stat_entry(STAT_ENTRIES, 1u, 0u, 0);
    check("the record after a refused one reads back", call(thunk_stat_read, read_args, 4u) == 0u);
    const uint32_t after_refusal = peek32(TASK_OUT);
    check("its read completes", wait_task(after_refusal) == TASK_SUCCESS);
    check("its read result", call(thunk_stat_read_result,
        (const uint32_t[]){after_refusal, 1u, REQUEST, 32u, TAG_OUT}, 5u) == 0u);
    check("the value the failed upload wrote", peek64(STAT_ENTRIES + 8u) == 204);
    close_task(after_refusal);
    close_task(refused_task);
    recomp_live_backend_set(&presence_backend);

    /* --- a call with more records than the game's context holds is refused as
       a whole, never as an upload of a prefix that claims success. --- */
    for (uint32_t i = 0u; i < 17u; ++i) {
        set_stat_record(UPLOAD_RECORDS + i * 0x18u, local_xuid, UPLOAD_BOARD + i, 1u,
            UPLOAD_ENTRIES + i * 16u);
        set_stat_entry(UPLOAD_ENTRIES + i * 16u, 1u, 2u, 300 + (int64_t)i);
    }
    poke32(TASK_OUT, 0xabcdef01u);
    check("a seventeen-record stat write is refused",
        call(thunk_stat_write, (const uint32_t[]){17u, UPLOAD_RECORDS, 0u, TASK_OUT}, 4u) == E_FAIL);
    check("and leaves no task", peek32(TASK_OUT) == 0xabcdef01u);
    /* Nothing of it reached the backend: the twelve boards keep the earlier
       write and the four a task could have held hold none of the refused values. */
    bool refused_untouched = true;
    for (uint32_t i = 0u; i < 16u; ++i) {
        set_stat_record(REQUEST, local_xuid, UPLOAD_BOARD + i, 1u, STAT_ENTRIES);
        set_stat_entry(STAT_ENTRIES, 1u, 0u, 0);
        if (call(thunk_stat_read, read_args, 4u) != 0u) {
            refused_untouched = false;
            break;
        }
        const uint32_t read = peek32(TASK_OUT);
        refused_untouched = refused_untouched && wait_task(read) == TASK_SUCCESS &&
            call(thunk_stat_read_result, (const uint32_t[]){read, 1u, REQUEST, 32u, TAG_OUT}, 5u) == 0u &&
            peek64(STAT_ENTRIES + 8u) == (i < 12u ? 100 + (int64_t)i : 0);
        close_task(read);
    }
    check("the refused call wrote no record", refused_untouched);

    set_stat_record(REQUEST, local_xuid, 7u, 62u, GROUP7_STATS);
    for (uint16_t id = 0u; id < 59u; ++id) set_stat_entry(GROUP7_STATS + id * 16u, id, 0u, 0);
    set_stat_entry(GROUP7_STATS + 59u * 16u, 0xfffdu, 4u, 0);
    set_stat_entry(GROUP7_STATS + 60u * 16u, 0xfffeu, 2u, 0);
    set_stat_entry(GROUP7_STATS + 61u * 16u, 0xffffu, 0u, 0);
    set_stat_entry(GROUP7_STATS + 62u * 16u, 0x7fffu, 1u, 0); /* beyond the read's 62 */
    check("group 7 read starts",
        call(thunk_stat_read, (const uint32_t[]){1u, REQUEST, 0u, TASK_OUT}, 4u) == 0u);
    const uint32_t group7_read = peek32(TASK_OUT);
    check("group 7 read completes", wait_task(group7_read) == TASK_SUCCESS);
    check("group 7 read result", call(thunk_stat_read_result,
        (const uint32_t[]){group7_read, 1u, REQUEST, 32u, TAG_OUT}, 5u) == 0u);
    bool group7_ok = true;
    for (uint16_t id = 0u; id < 59u; ++id) {
        const uint32_t entry = GROUP7_STATS + id * 16u;
        group7_ok = group7_ok && peek16(entry) == id && peek32(entry + 4u) == 2u &&
            peek64(entry + 8u) == group7_base + id;
    }
    check("group 7 keeps all 59 stored ids", group7_ok);
    check("group 7 gamertag pseudo", peek16(GROUP7_STATS + 59u * 16u) == 0xfffdu &&
        peek32(GROUP7_STATS + 59u * 16u + 4u) == 4u && peek32(GROUP7_STATS + 59u * 16u + 8u) == TAG_OUT &&
        memcmp(&guest[TAG_OUT], "L\0o\0c\0a\0l\0P\0l\0a\0y\0e\0r\0", 22u) == 0);
    check("group 7 score pseudo", peek16(GROUP7_STATS + 60u * 16u) == 0xfffeu &&
        peek32(GROUP7_STATS + 60u * 16u + 4u) == 2u &&
        peek64(GROUP7_STATS + 60u * 16u + 8u) == group7_score);
    check("group 7 rank pseudo", peek32(GROUP7_STATS + 61u * 16u + 4u) == 1u &&
        peek32(GROUP7_STATS + 61u * 16u + 8u) == 1u &&
        peek32(GROUP7_STATS + 61u * 16u + 12u) == 0u);
    check("group 7 wrote only the record's 62 entries", peek16(GROUP7_STATS + 62u * 16u) == 0x7fffu);
    close_task(group7_read);

    /* Group 7's own leaderboard spec: ids 0..59, -2 and -1, 62 entries a row. */
    uint16_t group7_ids[62];
    for (uint16_t id = 0u; id < 60u; ++id) group7_ids[id] = id;
    group7_ids[60] = 0xfffeu;
    group7_ids[61] = 0xffffu;
    memcpy(&guest[GROUP7_STAT_IDS], group7_ids, sizeof group7_ids);
    check("group 7 leaderboard starts",
        call(thunk_leader, (const uint32_t[]){0u, 1u, 4u, 7u, 62u, GROUP7_STAT_IDS, 0u, TASK_OUT}, 8u) == 0u);
    const uint32_t group7_leader = peek32(TASK_OUT);
    check("group 7 leaderboard completes", wait_task(group7_leader) == TASK_SUCCESS);
    check("group 7 leaderboard results", call(thunk_leader_results,
        (const uint32_t[]){group7_leader, 4u, LEADER_ROWS, 62u, GROUP7_LEADER_STATS,
            BOARD_OUT, ROWS_OUT, 32u, TAG_OUT}, 9u) == 0u);
    check("group 7 leaderboard board and rows", peek32(BOARD_OUT) == 7u && peek32(ROWS_OUT) == 1u);
    check("group 7 leaderboard first and last stored ids",
        peek16(GROUP7_LEADER_STATS) == 0u && peek64(GROUP7_LEADER_STATS + 8u) == group7_base &&
        peek16(GROUP7_LEADER_STATS + 59u * 16u) == 59u &&
        peek64(GROUP7_LEADER_STATS + 59u * 16u + 8u) == group7_base + 59);
    check("group 7 leaderboard score and rank",
        peek16(GROUP7_LEADER_STATS + 60u * 16u) == 0xfffeu &&
        peek64(GROUP7_LEADER_STATS + 60u * 16u + 8u) == group7_score &&
        peek16(GROUP7_LEADER_STATS + 61u * 16u) == 0xffffu &&
        peek32(GROUP7_LEADER_STATS + 61u * 16u + 8u) == 1u);
    close_task(group7_leader);

    /* --- feedback and the string logon verifies --- */
    const uint32_t feedback_args[8] = {0u, peek32(USERS), peek32(USERS + 4u),
        0u, 5u, STAT_ENTRIES, 0u, TASK_OUT};
    check("feedback returns S_OK", call(thunk_feedback, feedback_args, 8u) == 0u);
    const uint32_t feedback_task = peek32(TASK_OUT);
    check("feedback completes", wait_task(feedback_task) == TASK_SUCCESS);
    close_task(feedback_task);
    check("string verify returns S_OK", call(thunk_string_verify,
        (const uint32_t[]){0u, 0u, 0u, 0u, TASK_OUT}, 5u) == 0u);
    const uint32_t verify_task = peek32(TASK_OUT);
    check("string verify completes", verify_task != 0u && wait_task(verify_task) == TASK_SUCCESS);
    close_task(verify_task);

    /* --- keys, QoS --- */
    check("register key", call2(thunk_register_key, KID_OUT, KEY_OUT) == 0u);
    check("unregister key", call1(thunk_unregister_key, KID_OUT) == 0u);
    check("qos listen", call(thunk_qos_listen,
        (const uint32_t[]){KID_OUT, 0u, 0u, 0u, 1u}, 5u) == 0u);
    uint32_t qos_args[12] = {1u, 0u, 0u, 0u, 0u, 0u, 0u, 8u, 0u, 0u, 0u, OUT + 0x100u};
    check("qos lookup", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos = peek32(OUT + 0x100u);
    check("qos handle", qos != 0u && peek32(qos + 4u) == 0u && peek32(qos) == 1u);
    check("qos entries complete", (guest[qos + 8u] & 1u) == 1u && peek16(qos + 8u + 0x0eu) == 50u);

    /* A search probes one address per result, up to 25. The handle must carry
       all 25 entries and a second lookup must not alias the first one. */
    qos_args[0] = 25u;
    check("qos lookup 25", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos25 = peek32(OUT + 0x100u);
    const uint32_t qos25_last = qos25 + 8u + 24u * 0x18u;
    check("qos 25 handle is separate", qos25 != 0u && qos25 != qos);
    check("qos 25 entries", peek32(qos25) == 25u && peek32(qos25 + 4u) == 0u &&
        (guest[qos25 + 8u] & 1u) == 1u && (guest[qos25_last] & 1u) == 1u &&
        peek16(qos25_last + 0x0eu) == 50u);
    check("qos entry past 8 is inside the handle", qos25_last + 0x18u <= qos25 + 8u + 25u * 0x18u);
    check("qos release", call1(thunk_qos_release, qos) == 0u);
    check("qos release 25", call1(thunk_qos_release, qos25) == 0u);

    /* A released handle can be reused, and unqueried entries stay incomplete. */
    qos_args[0] = 2u;
    check("qos lookup 2", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos2 = peek32(OUT + 0x100u);
    check("qos 2 handle", qos2 != 0u && peek32(qos2) == 2u &&
        (guest[qos2 + 8u] & 1u) == 1u && (guest[qos2 + 8u + 0x18u] & 1u) == 1u &&
        (guest[qos2 + 8u + 2u * 0x18u] & 1u) == 0u);
    check("qos release 2", call1(thunk_qos_release, qos2) == 0u);

    /* A measured lookup: the addresses reach the transport, the guest polls
       the pending count, and each XNQOSINFO carries the probe counts and the
       min/median the transport reported. */
    const uint32_t qos_ina[3] = {0x0a000011u, 0x0a000012u, 0x0a000013u};
    poke32(QOS_XNADDRS, QOS_XNADDR_1);
    poke32(QOS_XNADDRS + 4u, QOS_XNADDR_2);
    poke32(QOS_XNADDRS + 8u, QOS_XNADDR_3);
    poke32(QOS_XNADDR_1, qos_ina[0]);
    poke32(QOS_XNADDR_1 + 4u, qos_ina[0]);
    poke32(QOS_XNADDR_2, qos_ina[1]);
    poke32(QOS_XNADDR_2 + 4u, qos_ina[1]);
    poke32(QOS_XNADDR_3, qos_ina[2]);
    poke32(QOS_XNADDR_3 + 4u, qos_ina[2]);
    qos_stub_pending_start = true;
    const unsigned qos_starts_before = qos_starts;
    qos_args[0] = 3u;
    qos_args[1] = QOS_XNADDRS;
    check("measured qos lookup", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos_measured = peek32(OUT + 0x100u);
    check("qos addresses reach the transport", qos_starts == qos_starts_before + 1u &&
        qos_stub_addresses[0] == qos_ina[0] && qos_stub_addresses[1] == qos_ina[1] &&
        qos_stub_addresses[2] == qos_ina[2]);
    check("qos starts with every entry pending", qos_measured != 0u && peek32(qos_measured) == 3u &&
        peek32(qos_measured + 4u) == 3u && (guest[qos_measured + 8u] & 1u) == 0u &&
        (guest[qos_measured + 8u + 2u * 0x18u] & 1u) == 0u);

    /* One answer arrives: the pending count falls, and that entry is ready
       with the contact flag, the probe counts and its min/median. */
    memset(&qos_stub_entries[0], 0, sizeof qos_stub_entries[0]);
    qos_stub_entries[0].state = RECOMP_LIVE_QOS_ANSWERED;
    qos_stub_entries[0].rtt_min_ms = 73u;
    qos_stub_entries[0].rtt_med_ms = 119u;
    qos_stub_entries[0].probes_sent = 5u;
    qos_stub_entries[0].probes_received = 4u;
    recomp_live_pump(1000u);
    const uint32_t qos_entry0 = qos_measured + 8u;
    check("one qos entry answers", peek32(qos_measured + 4u) == 2u && guest[qos_entry0] == 3u &&
        peek16(qos_entry0 + 2u) == 5u && peek16(qos_entry0 + 4u) == 4u &&
        peek16(qos_entry0 + 0x0cu) == 73u && peek16(qos_entry0 + 0x0eu) == 119u);

    /* An old runner falls back to 50 ms; an address with no route is the
       console's no-reply entry, which the game sorts last and draws no bars
       for. Both are complete, so the search stops waiting. */
    memset(&qos_stub_entries[1], 0, sizeof qos_stub_entries[1]);
    qos_stub_entries[1].state = RECOMP_LIVE_QOS_FALLBACK;
    qos_stub_entries[1].probes_sent = 5u;
    memset(&qos_stub_entries[2], 0, sizeof qos_stub_entries[2]);
    qos_stub_entries[2].state = RECOMP_LIVE_QOS_NO_REPLY;
    recomp_live_pump(1016u);
    const uint32_t qos_entry1 = qos_measured + 8u + 0x18u;
    const uint32_t qos_entry2 = qos_measured + 8u + 2u * 0x18u;
    check("an old runner is complete at 50 ms", peek32(qos_measured + 4u) == 0u && guest[qos_entry1] == 1u &&
        peek16(qos_entry1 + 2u) == 5u && peek16(qos_entry1 + 0x0eu) == 50u);
    check("a no-reply entry is complete with no RTT", guest[qos_entry2] == 1u &&
        peek16(qos_entry2 + 0x0eu) == 0xffffu);
    const unsigned qos_stops_before = qos_stops;
    check("qos measured handle releases", call1(thunk_qos_release, qos_measured) == 0u &&
        qos_stops == qos_stops_before + 1u);

    /* Rollback safety for QoS handles: releasing a peer's QoS handle on a
       speculative frame must survive a rewind, and a hidden replay of a
       speculative lookup must reclaim the slot without restarting probes. */
    qos_stub_pending_start = true;
    memset(qos_stub_entries, 0, sizeof qos_stub_entries);
    qos_stub_entries[0].state = RECOMP_LIVE_QOS_PENDING;
    qos_args[0] = 1u;
    qos_args[1] = QOS_XNADDRS;
    check("qos pre-rollback lookup", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos_prev = peek32(OUT + 0x100u);
    stub_rollback_active = true;
    stub_rollback_hidden = false;
    stub_rollback_frame = 101u;
    const unsigned qos_stops_rb = qos_stops;
    const unsigned qos_starts_rb = qos_starts;
    check("qos speculative release defers transport stop",
        call1(thunk_qos_release, qos_prev) == 0u && qos_stops == qos_stops_rb);
    check("qos speculative lookup allocates new slot", call(thunk_qos_lookup, qos_args, 12u) == 0u);
    const uint32_t qos_spec = peek32(OUT + 0x100u);
    check("qos speculative lookup is distinct and started once",
        qos_spec != 0u && qos_spec != qos_prev && qos_starts == qos_starts_rb + 1u);
    /* Rewind before frame 100: restore qos_prev's pending header as guest RAM
       snapshot load would, and verify pump still refreshes qos_prev. */
    recomp_live_xapi_rollback_rewind(99u);
    stub_rollback_hidden = true;
    stub_rollback_frame = 99u;
    poke32(qos_prev, 1u);
    poke32(qos_prev + 4u, 1u);
    qos_stub_entries[0].state = RECOMP_LIVE_QOS_ANSWERED;
    qos_stub_entries[0].rtt_min_ms = 22u;
    qos_stub_entries[0].rtt_med_ms = 31u;
    recomp_live_pump(1032u);
    check("rewound qos handle still refreshes after deferred release",
        peek32(qos_prev + 4u) == 0u && peek16(qos_prev + 8u + 0x0eu) == 31u);
    /* Hidden replay of frame 100: release qos_prev and reclaim qos_spec without
       starting a duplicate transport probe. */
    stub_rollback_frame = 101u;
    check("qos hidden replay release succeeds", call1(thunk_qos_release, qos_prev) == 0u);
    poke32(OUT + 0x100u, 0u);
    check("qos hidden replay reclaims speculative slot",
        call(thunk_qos_lookup, qos_args, 12u) == 0u && peek32(OUT + 0x100u) == qos_spec &&
        qos_starts == qos_starts_rb + 1u);
    /* End rollback: deferred release of qos_prev stops transport probe; qos_spec
       stays alive until explicitly released. */
    stub_rollback_active = false;
    stub_rollback_hidden = false;
    stub_rollback_frame = 0u;
    recomp_live_pump(1048u);
    check("deferred qos release stops transport after rollback ends", qos_stops == qos_stops_rb + 1u);
    check("reclaimed qos handle releases cleanly after rollback",
        call1(thunk_qos_release, qos_spec) == 0u && qos_stops == qos_stops_rb + 2u);

    /* --- XNet identity, link and startup --- */
    check("link up", call0(thunk_link_status) == 0x0bu);
    memset(&guest[OUT], 0, 0x40u);
    check("title xnaddr", call1(thunk_title_xnaddr, OUT) == 0xe6u);
    check("xnaddr is the virtual address", guest[OUT] == 10u && guest[OUT + 3u] == 1u &&
        guest[OUT + 4u] == 10u && guest[OUT + 10u] == 0x00u && guest[OUT + 11u] == 0x50u &&
        guest[OUT + 12u] == 0xf2u);
    memset(&guest[OUT], 0, 0x40u);
    check("random bytes", call2(thunk_random, OUT, 16u) == 0u);
    int random_nonzero = 0;
    for (unsigned i = 0u; i < 16u; ++i) random_nonzero |= guest[OUT + i] != 0u;
    check("random fills", random_nonzero);
    check("xnet startup", call1(thunk_xnet_startup, OUT) == 0u);
    check("wsa startup", call2(thunk_wsa_startup, 0x202u, OUT) == 0u);
    check("xonline startup", call1(thunk_xonline_startup, 0u) == 0u);

    /* A server code that is not an HRESULT failure must not read as success in
       a guest task: it reports E_FAIL. */
    corrupt_inner = presence_inner;
    corrupt_backend = *presence_inner;
    corrupt_backend.poll = corrupting_poll;
    recomp_live_backend_set(&corrupt_backend);
    corrupt_polls = 1u;
    const uint32_t bad_mutelist[6] = {0u, 250u, 0u, TASK_OUT, MUTES, COUNT_OUT};
    check("a task with a bad server code starts", call(thunk_mutelist_get, bad_mutelist, 6u) == 0u);
    const uint32_t bad_task = peek32(TASK_OUT);
    check("a non-failure server code becomes E_FAIL", wait_task(bad_task) == E_FAIL);
    close_task(bad_task);
    recomp_live_backend_set(&presence_backend);

    /* Logging off forgets every peer and route the account introduced. */
    const unsigned forgotten = forget_calls;
    const unsigned logoffs = logoff_calls;
    check("xonline cleanup", call0(thunk_xonline_cleanup) == 0u && forget_calls == forgotten + 1u &&
        forget_ina == 0u);
    check("xonline cleanup logs the backend off", logoff_calls == logoffs + 1u);

    /* --- handles the game closes twice, or closes with none --- */
    check("close zero", call1(thunk_task_close, 0u) == 0u);
    check("close unknown", call1(thunk_task_close, 0x12345678u) == 0u);
    check("continue unknown", call1(thunk_task_continue, 0x12345678u) == E_INVALIDARG);
    check("logon results unknown", call1(thunk_logon_results, 0x12345678u) == E_INVALIDARG);

    /* A reset leaves no task and no guest pool address behind. */
    check("a feedback task starts for the reset", call(thunk_feedback, feedback_args, 8u) == 0u);
    const uint32_t reset_task = peek32(TASK_OUT);
    check("the logon users array is set before the reset", call0(thunk_logon_users) != 0u);
    const unsigned forgets_before_reset = forget_calls;
    forget_ina = 0x12345678u;
    recomp_live_xapi_reset();
    check("a reset forgets the logon users array", call0(thunk_logon_users) == 0u);
    check("a reset forgets the tasks", call1(thunk_task_continue, reset_task) == E_INVALIDARG);
    check("a reset forgets transport routes", forget_calls == forgets_before_reset + 1u && forget_ina == 0u);

    test_profile_former_mac(&presence_backend);

    recomp_live_backend_set(NULL);
    check("live is off again", recomp_live_lookup(thunk_get_users) == NULL);
    if (failures != 0) fprintf(stderr, "%d failure(s)\n", failures);
    else fprintf(stderr, "live xapi: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
