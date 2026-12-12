/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for DOA TV (live_tv.c): shadow-host datagram synthesis & retail
   validator checks, 1..8 player roster ordering, browser/channel surfing,
   waitlist 10 s offer prompt, on-demand msg10 publishing, and step-back. */
#include "game_state.h"
#include "kernel_abi.h"
#include "live_backend.h"
#include "live_session.h"
#include "live_transport.h"
#include "live_tv.h"
#include "live_tv_shadow.h"
#include "overlay_text.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "live_tv_test: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures; \
        } \
    } while (0)

/* --- Fake guest memory and runtime stubs -------------------------------- */

static uint8_t page_table_ram[0x1000]; /* 0x007c0000..0x007c1000 */
static uint8_t low_ram[0x10000];   /* 0x00870000..0x00880000 */
static uint8_t mode_ram[0x10000];  /* 0x008a0000..0x008b0000 */
static uint8_t fe_ram[0x10000];    /* 0x00df0000..0x00e00000 */
static uint8_t live_ram[0x30000];  /* 0x00f00000..0x00f30000 */
static uint8_t stack_ram[0x1000];

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= 0x007c0000u && address + width <= 0x007c1000u) return page_table_ram + (address - 0x007c0000u);
    if (address >= 0x00870000u && address + width <= 0x00880000u) return low_ram + (address - 0x00870000u);
    if (address >= 0x008a0000u && address + width <= 0x008b0000u) return mode_ram + (address - 0x008a0000u);
    if (address >= 0x00df0000u && address + width <= 0x00e00000u) return fe_ram + (address - 0x00df0000u);
    if (address >= 0x00f00000u && address + width <= 0x00f30000u) return live_ram + (address - 0x00f00000u);
    if (address >= 0x00001000u && address + width <= 0x00002000u) return stack_ram + (address - 0x00001000u);
    fprintf(stderr, "live_tv_test: unmapped guest access 0x%08x+%zu\n", address, width);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

static unsigned guest_join_calls;
static unsigned guest_leave_calls;
static unsigned guest_teardown_calls;
void recomp_dispatch_indirect_site(uint32_t guest_address, uint32_t caller_esp, const char *member, int line)
{
    (void)caller_esp;
    (void)member;
    (void)line;
    if (guest_address == 0x002a4300u) ++guest_join_calls;
    else if (guest_address == 0x002a4560u) {
        ++guest_leave_calls;
        *recomp_memory_u32(0x00f24904u) = 6u; /* g_online_state = 6 */
    } else if (guest_address == 0x002a3ea0u) {
        ++guest_teardown_calls;
    }
}

void sub_002AF610(void) {}
void sub_002AFC30(void) {}

static uint64_t roster_xuid(const uint8_t *slots, unsigned slot)
{
    uint64_t xuid = 0u;
    memcpy(&xuid, slots + slot * 0x5eu + 0x24u, 8u);
    return xuid;
}

/* The lobby list frame records the table it was shown. */
static uint32_t list_seen_count;
static uint64_t list_seen_xuids[8];
static uint32_t list_seen_records[8];
static unsigned list_mutate_mode;

void sub_0008DC80(void)
{
    list_seen_count = *recomp_memory_u32(0x00f099ecu);
    for (uint32_t i = 0u; i < 8u; ++i) {
        list_seen_xuids[i] = roster_xuid(recomp_memory(0x00f096f8u, 8u * 0x5eu), i);
        list_seen_records[i] = *recomp_memory_u32(0x00f192a8u + 4u * i);
    }
    if (list_mutate_mode == 1u && list_seen_count >= 3u) {
        /* Mutate the third visible player's flags byte and record pointer. */
        *recomp_memory(0x00f096f8u + 2u * 0x5eu + 0x5cu, 1u) = 0x42u;
        *recomp_memory_u32(0x00f192a8u + 2u * 4u) = 0x00b00000u;
    } else if (list_mutate_mode == 2u) {
        *recomp_memory_u32(0x00f099ecu) = 0u;
    } else if (list_mutate_mode == 3u && list_seen_count > 1u) {
        *recomp_memory_u32(0x00f099ecu) = list_seen_count - 1u;
    }
}

static bool rollback_active, rollback_hidden;
bool recomp_live_rollback_active(void) { return rollback_active; }
bool recomp_live_rollback_hidden(void) { return rollback_hidden; }

/* --- Transport capture stubs -------------------------------------------- */

static RecompLiveGuestSendInterceptor installed_interceptor;
static uint8_t injected_packets[16][1200];
static size_t injected_sizes[16];
static unsigned injected_count;
static unsigned leave_calls;
static unsigned guest_send_calls;
static uint8_t last_guest_send[64];
static size_t last_guest_send_size;

void recomp_live_transport_set_guest_send_interceptor(RecompLiveGuestSendInterceptor interceptor)
{
    installed_interceptor = interceptor;
}

void recomp_live_transport_inject_guest(uint32_t virtual_ina, const uint8_t *data, size_t size)
{
    (void)virtual_ina;
    if (injected_count < 16u && size <= sizeof injected_packets[0]) {
        memcpy(injected_packets[injected_count], data, size);
        injected_sizes[injected_count] = size;
        ++injected_count;
    }
}

void recomp_live_transport_session_leave(uint32_t virtual_ina)
{
    (void)virtual_ina;
    ++leave_calls;
}

int recomp_live_transport_guest_send(uint32_t virtual_ina, uint16_t port, const uint8_t *data, size_t size)
{
    (void)virtual_ina;
    (void)port;
    ++guest_send_calls;
    if (size <= sizeof last_guest_send) {
        memcpy(last_guest_send, data, size);
        last_guest_send_size = size;
    }
    return (int)size;
}

/* --- Mock Live backend -------------------------------------------------- */

static struct {
    RecompLiveUser me;
    RecompLiveTvCallbacks cbs;
    RecompLiveTvRow rows[4];
    uint32_t row_count;
    uint8_t last_watch_kid[8];
    uint8_t last_watch_action;
    unsigned watch_calls;
    unsigned find_calls;
    unsigned publish_calls;
    uint8_t last_publish_kind;
    uint16_t last_publish_size;
    unsigned lobby_state_calls;
    RecompLiveTvStatus next_status;
    RecompLiveSession find_session;
    uint32_t next_req;
    uint32_t last_list_req;
    uint32_t last_watch_req;
    uint32_t last_find_req;
} mock;

static bool mock_local_user(void *s, RecompLiveUser *u) { (void)s; *u = mock.me; return true; }
static RecompLiveRequest mock_find(void *s, const uint8_t kid[8])
{
    (void)s; (void)kid;
    ++mock.find_calls;
    mock.last_find_req = ++mock.next_req;
    return mock.last_find_req;
}
static uint32_t mock_results(void *s, RecompLiveRequest req, RecompLiveSession *out, uint32_t cap)
{
    (void)s;
    if (req != mock.last_find_req || cap == 0u) return 0u;
    out[0] = mock.find_session;
    return 1u;
}
static RecompLiveStatus mock_poll(void *s, RecompLiveRequest req, uint32_t *hr)
{
    (void)s; (void)req;
    if (hr != NULL) *hr = 0u;
    return RECOMP_LIVE_DONE;
}
static void mock_release(void *s, RecompLiveRequest req) { (void)s; (void)req; }
static RecompLiveRequest mock_tv_list(void *s)
{
    (void)s;
    mock.last_list_req = ++mock.next_req;
    return mock.last_list_req;
}
static uint32_t mock_tv_rows(void *s, RecompLiveRequest req, RecompLiveTvRow *out, uint32_t cap)
{
    (void)s;
    if (req != mock.last_list_req) return 0u;
    const uint32_t n = mock.row_count < cap ? mock.row_count : cap;
    memcpy(out, mock.rows, n * sizeof *out);
    return n;
}
static RecompLiveRequest mock_tv_watch(void *s, const uint8_t kid[8], uint8_t action)
{
    (void)s;
    ++mock.watch_calls;
    if (kid != NULL) memcpy(mock.last_watch_kid, kid, 8u);
    mock.last_watch_action = action;
    mock.last_watch_req = ++mock.next_req;
    return mock.last_watch_req;
}
static bool mock_tv_status(void *s, RecompLiveRequest req, RecompLiveTvStatus *out)
{
    (void)s;
    if (req != mock.last_watch_req) return false;
    *out = mock.next_status;
    return true;
}
static void mock_tv_lobby_state(void *s, const RecompLiveTvState *st) { (void)s; (void)st; ++mock.lobby_state_calls; }
static void mock_tv_publish(void *s, const uint8_t kid[8], uint8_t kind, const uint8_t *p, uint16_t sz)
{
    (void)s; (void)kid; (void)p;
    ++mock.publish_calls;
    mock.last_publish_kind = kind;
    mock.last_publish_size = sz;
}
static void mock_tv_set_callbacks(void *s, const RecompLiveTvCallbacks *c)
{
    (void)s;
    if (c != NULL) mock.cbs = *c;
    else memset(&mock.cbs, 0, sizeof mock.cbs);
}

static RecompLiveBackend mock_backend;

static void reset_all(void)
{
    memset(page_table_ram, 0, sizeof page_table_ram);
    memset(low_ram, 0, sizeof low_ram);
    memset(mode_ram, 0, sizeof mode_ram);
    memset(fe_ram, 0, sizeof fe_ram);
    memset(live_ram, 0, sizeof live_ram);
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.registers.esp = 0x00001800u;
    recomp_runtime.memory_region_count = 1u; /* mark guest RAM available */
    *recomp_memory(0x00878392u, 1u) = 21u;   /* default to DOA ONLINE frontend (g_game_mode = 21) */
    memset(&mock, 0, sizeof mock);
    mock.me.xuid = 0x0009000000000099ull;
    snprintf(mock.me.gamertag, sizeof mock.me.gamertag, "SPECTATOR");
    mock.me.address.virtual_ina = 0x0900010au;
    mock.me.address.port = 1000u;

    memset(&mock_backend, 0, sizeof mock_backend);
    mock_backend.local_user = mock_local_user;
    mock_backend.find = mock_find;
    mock_backend.results = mock_results;
    mock_backend.poll = mock_poll;
    mock_backend.release = mock_release;
    mock_backend.tv_list = mock_tv_list;
    mock_backend.tv_rows = mock_tv_rows;
    mock_backend.tv_watch = mock_tv_watch;
    mock_backend.tv_status = mock_tv_status;
    mock_backend.tv_lobby_state = mock_tv_lobby_state;
    mock_backend.tv_publish = mock_tv_publish;
    mock_backend.tv_set_callbacks = mock_tv_set_callbacks;

    recomp_live_tv_set_native_ui(false);
    recomp_live_backend_set(&mock_backend);
    recomp_live_tv_attach_backend(&mock_backend);
    injected_count = 0u;
    leave_calls = 0u;
    guest_join_calls = 0u;
    guest_leave_calls = 0u;
    guest_teardown_calls = 0u;
    guest_send_calls = 0u;
    rollback_active = rollback_hidden = false;
}

static void press_pad(uint16_t buttons, uint8_t analog_idx, uint64_t t_ms)
{
    RecompInputGamepad pad;
    memset(&pad, 0, sizeof pad);
    pad.buttons = buttons;
    if (analog_idx < RECOMP_INPUT_ANALOG_BUTTON_COUNT) pad.analog_buttons[analog_idx] = 255u;
    recomp_live_tv_filter_pad(0u, &pad, t_ms);
    /* Release on next frame so edge detection resets cleanly. */
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, t_ms + 16u);
}

/* 1. Shadow-host datagrams must satisfy recomp_live_game_datagram_ok and keep
      local spectator in slot >= 2 for both 1-player and 8-player full lobbies. */
static void test_shadow_datagrams_and_roster(void)
{
    reset_all();
    RecompLiveTvState st;
    memset(&st, 0, sizeof st);
    st.player_count = 1u;
    st.players[0].xuid = 0x0009000000000010ull;
    st.players[0].virtual_ina = 0x0100010au;
    snprintf(st.players[0].gamertag, sizeof st.players[0].gamertag, "HOSTONE");
    st.players[0].flags = 0x80u;

    uint8_t buf[1024];
    const size_t n2 = recomp_live_tv_build_type2(buf, sizeof buf, &st, &mock.me);
    CHECK(n2 > 0u && recomp_live_game_datagram_ok(buf, n2));
    CHECK(buf[0x34u] == 3u); /* Host in slot 0, placeholder in slot 1, spectator in slot 2! */
    uint64_t slot2_xuid = 0u;
    memcpy(&slot2_xuid, buf + 0x39u + 2u * 0x5eu + 0x24u, 8u);
    CHECK(slot2_xuid == mock.me.xuid);

    /* Full 8-player lobby with fighters in slots 5 and 6 -> promoted to slots 0 and 1, spectator at slot 2, count 8. */
    st.player_count = 8u;
    for (uint8_t i = 0u; i < 8u; ++i) {
        st.players[i].xuid = 0x0009000000000010ull + i;
        st.players[i].virtual_ina = 0x0100010au + ((uint32_t)i << 24);
        snprintf(st.players[i].gamertag, sizeof st.players[i].gamertag, "P%u", (unsigned)i);
        st.players[i].flags = i == 0u ? 0x80u : 0u;
    }
    st.fighter0_xuid = st.players[5].xuid;
    st.fighter1_xuid = st.players[6].xuid;
    const size_t n10 = recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me);
    CHECK(n10 > 0u && recomp_live_game_datagram_ok(buf, n10));
    CHECK(buf[3] == 8u);
    uint64_t s0 = 0u, s1 = 0u, s2 = 0u;
    memcpy(&s0, buf + 8u + 0u * 0x5eu + 0x24u, 8u);
    memcpy(&s1, buf + 8u + 1u * 0x5eu + 0x24u, 8u);
    memcpy(&s2, buf + 8u + 2u * 0x5eu + 0x24u, 8u);
    CHECK(s0 == st.fighter0_xuid && s1 == st.fighter1_xuid && s2 == mock.me.xuid);

    /* msg08 role and msg10 record wrapping (with bit 31 first-frame injection). */
    const size_t n8 = recomp_live_tv_build_msg08_role(buf, sizeof buf, 4u, s0, 5u, 7u);
    CHECK(n8 == 20u && recomp_live_game_datagram_ok(buf, n8));

    uint8_t msg10_rec[0x170];
    memset(msg10_rec, 0, sizeof msg10_rec);
    msg10_rec[0x10] = 4u; /* subtype 4 (Single/Team frame) */
    msg10_rec[0x14] = 0x70u;
    msg10_rec[0x15] = 0x01u; /* size = 0x170 */
    const size_t n16 = recomp_live_tv_wrap_msg10(buf, sizeof buf, msg10_rec, sizeof msg10_rec, s0, true);
    CHECK(n16 == 3u + 0x170u && recomp_live_game_datagram_ok(buf, n16));
    CHECK((buf[3u + 0x13u] & 0x80u) != 0u); /* bit 31 forced on first frame */
}

static unsigned roster_local_count(const uint8_t *slots, unsigned count)
{
    unsigned n = 0u;
    for (unsigned i = 0u; i < count; ++i) n += roster_xuid(slots, i) == mock.me.xuid;
    return n;
}

/* 1b. A host state that still lists the viewer (who just backed out of the
       lobby) never seats them in slot 0 or 1, nor twice. */
static void test_shadow_roster_skips_stale_local_xuid(void)
{
    reset_all();
    static const uint64_t placeholder = 0x0009000000000001ull;
    RecompLiveTvState st;
    memset(&st, 0, sizeof st);
    st.player_count = 2u;
    st.players[0].xuid = 0x0009000000000010ull;
    st.players[0].flags = 0x80u;
    snprintf(st.players[0].gamertag, sizeof st.players[0].gamertag, "HOSTONE");
    st.players[1].xuid = mock.me.xuid;
    snprintf(st.players[1].gamertag, sizeof st.players[1].gamertag, "SPECTATOR");
    st.fighter0_xuid = st.players[0].xuid;
    st.fighter1_xuid = mock.me.xuid;

    uint8_t buf[1024];
    size_t n = recomp_live_tv_build_type2(buf, sizeof buf, &st, &mock.me);
    CHECK(n > 0u && recomp_live_game_datagram_ok(buf, n));
    CHECK(buf[0x34u] == 3u);
    CHECK(roster_xuid(buf + 0x39u, 0u) == st.players[0].xuid);
    CHECK(roster_xuid(buf + 0x39u, 1u) == placeholder);
    CHECK(roster_xuid(buf + 0x39u, 2u) == mock.me.xuid);
    CHECK(roster_local_count(buf + 0x39u, buf[0x34u]) == 1u);

    /* Viewer listed first and named fighter 0: the host still takes slot 0. */
    st.players[0].xuid = mock.me.xuid;
    st.players[1].xuid = 0x0009000000000010ull;
    st.fighter0_xuid = mock.me.xuid;
    st.fighter1_xuid = 0u;
    CHECK(recomp_live_tv_shadow_slot0_xuid(&st, &mock.me) == 0x0009000000000010ull);
    n = recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me);
    CHECK(n > 0u && recomp_live_game_datagram_ok(buf, n));
    CHECK(buf[3] == 3u);
    CHECK(roster_xuid(buf + 8u, 0u) == 0x0009000000000010ull);
    CHECK(roster_xuid(buf + 8u, 1u) == placeholder);
    CHECK(roster_local_count(buf + 8u, buf[3]) == 1u && roster_xuid(buf + 8u, 2u) == mock.me.xuid);

    /* A full lobby still listing the viewer: 7 real players plus the viewer. */
    st.player_count = 8u;
    for (uint8_t i = 0u; i < 8u; ++i) {
        st.players[i].xuid = i == 3u ? mock.me.xuid : 0x0009000000000010ull + i;
        st.players[i].flags = i == 0u ? 0x80u : 0u;
    }
    st.fighter0_xuid = mock.me.xuid;
    st.fighter1_xuid = mock.me.xuid;
    n = recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me);
    CHECK(n > 0u && buf[3] == 8u);
    CHECK(roster_xuid(buf + 8u, 0u) == st.players[0].xuid && roster_xuid(buf + 8u, 1u) == st.players[1].xuid);
    CHECK(roster_xuid(buf + 8u, 2u) == mock.me.xuid && roster_local_count(buf + 8u, buf[3]) == 1u);
    for (unsigned i = 0u; i < 8u; ++i) CHECK(roster_xuid(buf + 8u, i) != placeholder);
}

static void load_guest_roster(const uint8_t *slots, uint8_t count)
{
    memcpy(recomp_memory(0x00f096f8u, (size_t)count * 0x5eu), slots, (size_t)count * 0x5eu);
    *recomp_memory_u32(0x00f099ecu) = count;
    for (uint32_t i = 0u; i < 8u; ++i) *recomp_memory_u32(0x00f192a8u + 4u * i) = 0x00a00000u + i * 0x40u;
    memcpy(recomp_memory(0x00f191f4u, 8u), &mock.me.xuid, 8u);
}

/* 1c. While spectating, the lobby list sees only the real players: no
       Waiting placeholder and no viewer. The table is restored afterwards. */
static void test_lobby_list_hides_placeholder_and_viewer(void)
{
    reset_all();
    RecompFunction list_frame = recomp_live_tv_lookup(0x0008dc80u);
    CHECK(list_frame != NULL);
    if (list_frame == NULL) return;

    RecompLiveTvState st;
    memset(&st, 0, sizeof st);
    st.player_count = 1u;
    st.players[0].xuid = 0x0009000000000010ull;
    st.players[0].flags = 0x80u;
    uint8_t buf[1024];
    CHECK(recomp_live_tv_build_type2(buf, sizeof buf, &st, &mock.me) > 0u && buf[0x34u] == 3u);
    load_guest_roster(buf + 0x39u, buf[0x34u]);
    static uint8_t before[sizeof live_ram];
    memcpy(before, live_ram, sizeof before);
    list_frame();
    CHECK(list_seen_count == 1u);
    CHECK(list_seen_xuids[0] == st.players[0].xuid && list_seen_records[0] == 0x00a00000u);
    CHECK(memcmp(before, live_ram, sizeof before) == 0);

    /* Three real players: the list shows them in order with their own records. */
    st.player_count = 3u;
    st.players[1].xuid = 0x0009000000000011ull;
    st.players[2].xuid = 0x0009000000000012ull;
    st.fighter0_xuid = st.players[0].xuid;
    st.fighter1_xuid = st.players[1].xuid;
    CHECK(recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me) > 0u && buf[3] == 4u);
    load_guest_roster(buf + 8u, buf[3]);
    memcpy(before, live_ram, sizeof before);
    list_frame();
    CHECK(list_seen_count == 3u);
    CHECK(list_seen_xuids[0] == st.players[0].xuid && list_seen_xuids[1] == st.players[1].xuid &&
        list_seen_xuids[2] == st.players[2].xuid);
    CHECK(list_seen_records[0] == 0x00a00000u && list_seen_records[1] == 0x00a00040u &&
        list_seen_records[2] == 0x00a000c0u);
    CHECK(memcmp(before, live_ram, sizeof before) == 0);

    /* An emptied shadow table is shown empty and left unchanged. */
    *recomp_memory_u32(0x00f099ecu) = 0u;
    memcpy(before, live_ram, sizeof before);
    list_frame();
    CHECK(list_seen_count == 0u && memcmp(before, live_ram, sizeof before) == 0);

    /* Mutations to a visible entry map back to its original slot; a leave clear survives. */
    CHECK(recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me) > 0u && buf[3] == 4u);
    load_guest_roster(buf + 8u, buf[3]);
    list_mutate_mode = 1u;
    list_frame();
    list_mutate_mode = 0u;
    CHECK(*recomp_memory_u32(0x00f099ecu) == 4u);
    CHECK(*recomp_memory(0x00f096f8u + 3u * 0x5eu + 0x5cu, 1u) == 0x42u &&
        *recomp_memory_u32(0x00f192a8u + 3u * 4u) == 0x00b00000u);
    CHECK(roster_xuid(recomp_memory(0x00f096f8u, 8u * 0x5eu), 2u) == mock.me.xuid);

    list_mutate_mode = 2u;
    list_frame();
    list_mutate_mode = 0u;
    CHECK(*recomp_memory_u32(0x00f099ecu) == 0u);

    /* Non-zero count change inside body() restores the full shadow snapshot instead of leaving a compacted table. */
    CHECK(recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me) > 0u && buf[3] == 4u);
    load_guest_roster(buf + 8u, buf[3]);
    memcpy(before, live_ram, sizeof before);
    list_mutate_mode = 3u;
    list_frame();
    list_mutate_mode = 0u;
    CHECK(*recomp_memory_u32(0x00f099ecu) == 4u);
    CHECK(roster_xuid(recomp_memory(0x00f096f8u, 8u * 0x5eu), 2u) == mock.me.xuid);
    CHECK(memcmp(before, live_ram, sizeof before) == 0);

    /* Only placeholders and the viewer: the list sees an empty table, and the roster comes back intact. */
    static const uint64_t placeholder = 0x0009000000000001ull;
    CHECK(recomp_live_tv_build_type10(buf, sizeof buf, &st, &mock.me) > 0u && buf[3] == 4u);
    load_guest_roster(buf + 8u, buf[3]);
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (roster_xuid(recomp_memory(0x00f096f8u, 8u * 0x5eu), i) != mock.me.xuid)
            memcpy(recomp_memory(0x00f096f8u + i * 0x5eu + 0x24u, 8u), &placeholder, 8u);
    }
    memcpy(before, live_ram, sizeof before);
    list_frame();
    CHECK(list_seen_count == 0u);
    CHECK(*recomp_memory_u32(0x00f099ecu) == 4u);
    CHECK(memcmp(before, live_ram, sizeof before) == 0);

    /* A real lobby the viewer joined is shown unchanged, viewer included. */
    const uint32_t real_ina = 0x0100010au;
    memcpy(buf + 8u, &real_ina, 4u);
    load_guest_roster(buf + 8u, 4u);
    list_frame();
    CHECK(list_seen_count == 4u && list_seen_xuids[2] == mock.me.xuid);
}

/* 2. Browser, channel surfing, shadow interceptor, waitlist 10 s offer, and lobby-closed notice. */
static void test_browser_watch_waitlist_and_close(void)
{
    reset_all();
    const uint8_t kid_a[8] = {1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};
    const uint8_t kid_b[8] = {2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u};
    mock.row_count = 2u;
    memcpy(mock.rows[0].session.id.kid, kid_a, 8u);
    mock.rows[0].session.host.xuid = 0x0009000000000010ull;
    mock.rows[0].session.host.address.virtual_ina = 0x0100010au;
    snprintf(mock.rows[0].session.host.gamertag, 16u, "KASUMI");
    mock.rows[0].session.slots[0] = 2u; /* FULL 2/2 public lobby */
    mock.rows[0].session.slots[1] = 0u;
    mock.rows[0].flags = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    mock.rows[0].spectator_count = 3u;
    mock.rows[0].spectator_max = 16u;

    memcpy(mock.rows[1].session.id.kid, kid_b, 8u);
    mock.rows[1].session.host.xuid = 0x0009000000000020ull;
    mock.rows[1].session.host.address.virtual_ina = 0x0200010au;
    snprintf(mock.rows[1].session.host.gamertag, 16u, "AYANE");
    mock.rows[1].session.slots[0] = 1u;
    mock.rows[1].session.slots[1] = 7u; /* open lobby */
    mock.rows[1].spectator_max = 16u;

    memcpy(mock.next_status.kid, kid_a, 8u);
    mock.next_status.spectator_count = 4u;
    mock.next_status.spectator_max = 16u;
    mock.find_session = mock.rows[0].session;

    recomp_live_tv_open_browser();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER);
    recomp_live_tv_tick(100u);
    RecompOverlayText ov;
    recomp_live_tv_format_overlay(&ov);
    CHECK(ov.count == 2u && strstr(ov.line[0], "KASUMI") != NULL && strstr(ov.line[0], "FULL") != NULL);

    /* Press A to watch full lobby A -> enters WATCHING and calls online_session_join locally. */
    press_pad(0u, 0u, 120u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING && recomp_live_tv_spectating());
    CHECK(mock.last_watch_action == RECOMP_LIVE_TV_ACTION_WATCH && memcmp(mock.last_watch_kid, kid_a, 8u) == 0);
    recomp_live_tv_tick(150u);
    CHECK(guest_join_calls == 1u);

    /* Shadow interceptor swallows outgoing type-0 join and injects synthetic type-2. */
    uint8_t join_pkt[0x3c];
    memset(join_pkt, 0, sizeof join_pkt);
    join_pkt[2] = 0u;
    CHECK(installed_interceptor != NULL && installed_interceptor(0x0100010au, join_pkt, sizeof join_pkt));
    CHECK(injected_count >= 1u && injected_packets[0][2] == 2u &&
        recomp_live_game_datagram_ok(injected_packets[0], injected_sizes[0]));

    /* Hide overlay with Back, then trigger a 10 s slot offer -> must unhide automatically. */
    press_pad(0x0020u, 255u, 200u);
    recomp_live_tv_format_overlay(&ov);
    CHECK(recomp_overlay_empty(&ov));

    /* Press A on full lobby -> joins waitlist. */
    press_pad(0u, 0u, 250u);
    CHECK(mock.last_watch_action == RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN);

    /* Matchmaker sends 10 s slot offer -> unhides prompt; A accepts and transitions to JOINING. */
    RecompLiveTvNotify offer;
    memset(&offer, 0, sizeof offer);
    memcpy(offer.kid, kid_a, 8u);
    offer.event = RECOMP_LIVE_TV_EVENT_SLOT_OFFER;
    offer.value = 10u;
    mock.cbs.on_notify(&offer, mock.cbs.user);
    recomp_live_tv_format_overlay(&ov);
    CHECK(!recomp_overlay_empty(&ov) && strstr(ov.line[0], "SLOT OPEN") != NULL);
    press_pad(0u, 0u, 300u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_JOINING &&
        mock.last_watch_action == RECOMP_LIVE_TV_ACTION_WAITLIST_ACCEPT && mock.find_calls == 1u);

    /* Watch lobby B, then simulate host closing lobby -> returns to browser with notice. */
    recomp_live_tv_watch_kid(kid_b);
    recomp_live_tv_tick(400u);
    RecompLiveTvNotify closed;
    memset(&closed, 0, sizeof closed);
    memcpy(closed.kid, kid_b, 8u);
    closed.event = RECOMP_LIVE_TV_EVENT_CLOSED;
    mock.cbs.on_notify(&closed, mock.cbs.user);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER);
    recomp_live_tv_format_overlay(&ov);
    CHECK(ov.count >= 1u && strstr(ov.line[0], "Host closed lobby") != NULL);
}

/* 3. On-demand publishing (0 viewers -> 0 publishes; hidden rollback skipped) & non-host step-back. */
static void test_on_demand_publish_and_step_back(void)
{
    reset_all();
    const uint8_t kid[8] = {9u, 8u, 7u, 6u, 5u, 4u, 3u, 2u};
    memcpy(recomp_memory(0x00f21cdcu, 8u), kid, 8u);
    *recomp_memory_u32(0x00f099ecu) = 2u; /* 2 players in real lobby */
    uint32_t host_ina = 0x0500010au;
    memcpy(recomp_memory(0x00f096f8u, 4u), &host_ina, 4u);
    recomp_live_tv_tick(100u);

    uint8_t rec[0x170];
    memset(rec, 0, sizeof rec);
    rec[0x10] = 4u;
    rec[0x14] = 0x70u;
    rec[0x15] = 0x01u;
    /* 0 viewers -> must not publish. */
    recomp_live_tv_on_msg10_record(rec, sizeof rec);
    CHECK(mock.publish_calls == 0u && !recomp_live_tv_should_publish());

    /* Notify 2 viewers with us as publisher -> publishes header + frame! */
    RecompLiveTvNotify vn;
    memset(&vn, 0, sizeof vn);
    memcpy(vn.kid, kid, 8u);
    vn.event = RECOMP_LIVE_TV_EVENT_VIEWERS;
    vn.value = 2u;
    vn.xuid = mock.me.xuid;
    mock.cbs.on_notify(&vn, mock.cbs.user);
    CHECK(recomp_live_tv_should_publish() && recomp_live_tv_viewer_count() == 2u);
    recomp_live_tv_on_msg10_record(rec, sizeof rec);
    CHECK(mock.publish_calls == 2u && mock.last_publish_kind == RECOMP_LIVE_TV_STREAM_FRAME);

    /* Hidden rollback rerun must NOT publish. */
    rollback_active = rollback_hidden = true;
    recomp_live_tv_on_msg10_record(rec, sizeof rec);
    CHECK(mock.publish_calls == 2u);
    rollback_active = rollback_hidden = false;

    /* Non-host step-back while mid-fight queues "after match", then triggers when back on lobby page 21. */
    *recomp_memory_u32(0x00f1c93cu) = 0u; /* non-host */
    *recomp_memory_u32(0x00f09a44u) = 5u; /* mid-fight */
    CHECK(recomp_live_tv_request_step_back() && recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    /* Fight finishes -> lobby page 21 shown, match_role = 1 -> auto steps back! */
    *recomp_memory_u32(0x00f09a44u) = 1u;
    *recomp_memory(0x00f25208u + 0x9cu, 1u) = 1u;
    *recomp_memory(0x00f25208u + 0x96u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    recomp_live_tv_tick(200u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_STEPPING && guest_send_calls == 0u);
    CHECK(guest_leave_calls >= 1u && *recomp_memory_u32(0x00f25208u + 0x870u) == 4u);
    /* Once guest session clears AND session_lobby exits to page 2, enters slotless watching! */
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(230u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_STEPPING); /* still waiting on page 21 exit */
    *recomp_memory_u32(0x00f25208u) = 2u;
    recomp_live_tv_tick(250u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING && memcmp(mock.last_watch_kid, kid, 8u) == 0);
}

/* 4. Regression tests:
      (a) shadow_closing_ina keeps swallowing teardown datagrams during JOINING
          until g_session_player_count drops to 0;
      (b) watching a full lobby directly (Friends/OptiMatch, no browser rows)
          reads TV_STATE.public_open == 0 and enters the waitlist on A;
      (c) backend auto-syncs from recomp_live_backend() on tick without weak symbols. */
static void test_teardown_guard_direct_full_watch_and_backend_sync(void)
{
    reset_all();
    /* Verify backend auto-sync without explicit recomp_live_tv_attach_backend. */
    recomp_live_tv_attach_backend(NULL);
    CHECK(installed_interceptor == NULL);
    recomp_live_backend_set(&mock_backend);
    recomp_live_tv_tick(10u);
    CHECK(installed_interceptor != NULL);

    /* Watch a full lobby directly with zero browser rows (simulates Friends / OptiMatch entry). */
    const uint8_t kid_c[8] = {3u, 3u, 3u, 3u, 3u, 3u, 3u, 3u};
    mock.row_count = 0u;
    memcpy(mock.next_status.kid, kid_c, 8u);
    mock.next_status.spectator_count = 1u;
    mock.next_status.spectator_max = 16u;
    CHECK(recomp_live_tv_watch_kid(kid_c));

    RecompLiveTvState st;
    memset(&st, 0, sizeof st);
    memcpy(st.kid, kid_c, 8u);
    st.player_count = 2u;
    st.public_open = 0u; /* FULL lobby */
    st.spectator_count = 1u;
    st.players[0].xuid = 0x0009000000000030ull;
    st.players[0].virtual_ina = 0x0300010au;
    snprintf(st.players[0].gamertag, sizeof st.players[0].gamertag, "HAYABUSA");
    st.players[1].xuid = 0x0009000000000031ull;
    st.players[1].virtual_ina = 0x0400010au;
    snprintf(st.players[1].gamertag, sizeof st.players[1].gamertag, "HAYATE");
    mock.cbs.on_state(&st, mock.cbs.user);

    RecompOverlayText ov;
    recomp_live_tv_format_overlay(&ov);
    CHECK(strstr(ov.hint, "Join Waitlist") != NULL);
    press_pad(0u, 0u, 50u); /* A on full lobby entered via Friends/OptiMatch -> waitlist, NOT direct join */
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING &&
        mock.last_watch_action == RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN);

    /* Now open a slot and join while DOA2U still has shadow players (count == 3). */
    uint8_t join_pkt[0x3c];
    memset(join_pkt, 0, sizeof join_pkt);
    join_pkt[2] = 0u;
    CHECK(installed_interceptor(0x0300010au, join_pkt, sizeof join_pkt)); /* sets shadow_joined = true */
    *recomp_memory_u32(0x00f099ecu) = 3u; /* shadow session still closing */

    st.public_open = 1u;
    mock.cbs.on_state(&st, mock.cbs.user);
    mock.find_session.host.address.virtual_ina = 0x0300010au;
    memcpy(mock.find_session.id.kid, kid_c, 8u);
    CHECK(recomp_live_tv_request_join() && recomp_live_tv_mode() == RECOMP_LIVE_TV_JOINING);

    /* While g_session_player_count > 0, shadow-subnet datagrams MUST still be swallowed. */
    uint8_t leave_pkt[3] = {1u, 0u, 5u};
    const uint32_t shadow_ina = 0x01fefe0au; /* 10.254.254.1 */
    CHECK(installed_interceptor(shadow_ina, leave_pkt, sizeof leave_pkt));

    /* Once g_session_player_count drops to 0 and tick runs, teardown guard clears and real join fires. */
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(100u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_join_calls == 1u);
    CHECK(!installed_interceptor(0x0300010au, join_pkt, sizeof join_pkt));
    /* Shadow subnet remains swallowed even after returning to IDLE, and real join never queued type-17. */
    CHECK(installed_interceptor(shadow_ina, leave_pkt, sizeof leave_pkt));
    CHECK(leave_calls == 0u);
}

/* 5. Native 2x3 box grid navigation, join-when-back-in-lobby during IN_FIGHT,
      and session_lobby case-4 freeze regression guard. */
static void test_join_after_match_and_lobby_exit_freeze(void)
{
    reset_all();
    recomp_live_tv_set_native_ui(true);
    mock.row_count = 4u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        memset(mock.rows[i].session.id.kid, (int)(0x10u + i), 8u);
        mock.rows[i].session.host.xuid = 0x0009000000000050ull + i;
        mock.rows[i].session.host.address.virtual_ina = 0x0500010au + (i << 24);
        snprintf(mock.rows[i].session.host.gamertag, 16u, "HOST%u", i);
        mock.rows[i].session.slots[0] = 2u;
        mock.rows[i].session.slots[1] = 6u;
        mock.rows[i].flags = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
        mock.rows[i].spectator_max = 16u;
    }
    mock.find_session = mock.rows[3].session;

    /* Put DOA2U on DOA ONLINE main menu (page 2). */
    *recomp_memory(0x00f25208u + 0x9cu, 1u) = 1u;
    *recomp_memory(0x00f25208u + 0x96u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 2u;

    recomp_live_tv_open_browser();
    recomp_live_tv_tick(10u);

    /* 2-column grid navigation: 0 -> Right(1) -> Down(3). */
    RecompLiveTvUiSnapshot snap;
    press_pad(0x0008u, 255u, 20u); /* D-Pad Right -> box 1 */
    recomp_live_tv_ui_snapshot(&snap);
    CHECK(snap.selected_row == 1);
    press_pad(0x0002u, 255u, 40u); /* D-Pad Down -> box 3 */
    recomp_live_tv_ui_snapshot(&snap);
    CHECK(snap.selected_row == 3);

    /* Press A on box 3 -> enters WATCHING, shadow join succeeds, auto-transitions page 2 -> page 21. */
    press_pad(0u, 0u, 60u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING);
    recomp_live_tv_tick(80u);
    CHECK(guest_join_calls == 1u);

    uint8_t join_pkt[0x3c];
    memset(join_pkt, 0, sizeof join_pkt);
    join_pkt[2] = 0u;
    CHECK(installed_interceptor(mock.rows[3].session.host.address.virtual_ina, join_pkt, sizeof join_pkt));
    *recomp_memory_u32(0x00f24904u) = 0xau; /* g_online_state = in session */
    *recomp_memory_u32(0x00f099ecu) = 3u;
    recomp_live_tv_tick(100u);
    CHECK(*recomp_memory_u32(0x00f25208u + 0x84u) == 21u && *recomp_memory(0x00f25208u + 0x9au, 1u) == 1u);

    /* Simulate DOA2U finishing transition into page 21 (session_lobby) while match is live. */
    *recomp_memory(0x00f25208u + 0x98u, 1u) = 0u;
    *recomp_memory(0x00f25208u + 0x9au, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    RecompLiveTvState st;
    memset(&st, 0, sizeof st);
    memcpy(st.kid, mock.rows[3].session.id.kid, 8u);
    st.flags = RECOMP_LIVE_TV_FLAG_IN_FIGHT;
    st.player_count = 2u;
    st.public_open = 6u;
    st.players[0].xuid = mock.rows[3].session.host.xuid;
    st.players[0].virtual_ina = mock.rows[3].session.host.address.virtual_ina;
    snprintf(st.players[0].gamertag, sizeof st.players[0].gamertag, "HOST3");
    st.players[1].xuid = 0x0009000000000077ull;
    st.players[1].virtual_ina = 0x0700010au;
    snprintf(st.players[1].gamertag, sizeof st.players[1].gamertag, "CHALLENGER");
    mock.cbs.on_state(&st, mock.cbs.user);
    /* The viewer is told role 4, as a native joiner watching a match is; role 5 would count it down into the next match. */
    CHECK(injected_count > 0u && injected_packets[injected_count - 1u][2] == 8u &&
        injected_packets[injected_count - 1u][12] == 4u);

    /* Press A during IN_FIGHT -> arms join_after_match, does NOT leave WATCHING yet! */
    press_pad(0u, 0u, 120u);
    recomp_live_tv_ui_snapshot(&snap);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING && snap.join_after_match);

    /* Fight returns to lobby (!IN_FIGHT) -> auto-joins, calls online_session_leave + fallback teardown, sets case 4! */
    st.flags = 0u;
    mock.cbs.on_state(&st, mock.cbs.user);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_JOINING && guest_leave_calls >= 1u && guest_teardown_calls >= 1u);
    CHECK(*recomp_memory_u32(0x00f24904u) == 6u && *recomp_memory_u32(0x00f25208u + 0x870u) == 4u);

    /* Even when player count drops to 0, tick MUST NOT call online_session_join while still on page 21! */
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(150u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_JOINING && guest_join_calls == 1u);

    /* Once case 4 finishes exiting to page 2 (main_menu), real join fires cleanly! */
    *recomp_memory_u32(0x00f25208u) = 2u;
    recomp_live_tv_tick(180u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_join_calls == 2u);

    /* Watching again and pressing B on page 21 -> leaves cleanly via case 4 and reopens browser on page 2! */
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(200u);
    /* Shadow host answers type-5 heartbeat so DOA2U never times out or triggers host migration. */
    const unsigned prev_inj = injected_count;
    uint8_t ping_pkt[3] = {1u, 0u, 5u};
    CHECK(installed_interceptor(0x01fefe0au, ping_pkt, sizeof ping_pkt));
    CHECK(injected_count == prev_inj + 1u && injected_packets[prev_inj][2] == 5u);

    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory_u32(0x00f099ecu) = 3u;
    press_pad(0u, 1u, 220u); /* B while watching on page 21 */
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && *recomp_memory_u32(0x00f25208u + 0x870u) == 4u);
    *recomp_memory_u32(0x00f099ecu) = 0u;
    *recomp_memory_u32(0x00f25208u) = 2u;
    recomp_live_tv_tick(250u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER);

    /* Holding B for 6 consecutive frames while closing browser MUST NOT leak B to DOA2U! */
    RecompInputGamepad held_b;
    for (int f = 0; f < 6; ++f) {
        memset(&held_b, 0, sizeof held_b);
        held_b.analog_buttons[1] = 255u;
        recomp_live_tv_filter_pad(0u, &held_b, (uint64_t)(260 + f * 16));
        CHECK(held_b.analog_buttons[1] == 0u);
    }
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);

    /* Disconnect (NULL pad) resets held-button edge state so reconnecting with B pressed triggers cleanly. */
    recomp_live_tv_open_browser();
    recomp_live_tv_filter_pad(0u, NULL, 380u);
    memset(&held_b, 0, sizeof held_b);
    held_b.analog_buttons[1] = 255u;
    recomp_live_tv_filter_pad(0u, &held_b, 400u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    memset(&held_b, 0, sizeof held_b);
    recomp_live_tv_filter_pad(0u, &held_b, 401u);

    /* Host closing a watched lobby during a live fight (mode 5, match_setup page 24)
       must leave WATCHING immediately and reopen the browser once DOA2U returns to
       DOA ONLINE main menu, instead of getting stuck in WATCHING. */
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(402u);
    CHECK(installed_interceptor(0x01fefe0au, join_pkt, sizeof join_pkt));
    *recomp_memory(0x00878392u, 1u) = 5u; /* g_game_mode = 5 (match) */
    *recomp_memory(0x008a56d0u, 1u) = 5u; /* g_game_mode_state = 5 (in fight) */
    *recomp_memory_u32(0x00f25208u) = 24u; /* match_setup */
    *recomp_memory_u32(0x00f099ecu) = 3u;
    RecompLiveTvNotify closed_fight;
    memset(&closed_fight, 0, sizeof closed_fight);
    memcpy(closed_fight.kid, mock.rows[0].session.id.kid, 8u);
    closed_fight.event = RECOMP_LIVE_TV_EVENT_CLOSED;
    mock.cbs.on_notify(&closed_fight, mock.cbs.user);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 2u;
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(406u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER);

    /* Pressing B to leave while watching a live fight (mode 5, match_setup page 24)
       must likewise arm browser reopen for when DOA2U returns to main menu. */
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(408u);
    CHECK(installed_interceptor(0x01fefe0au, join_pkt, sizeof join_pkt));
    *recomp_memory(0x00878392u, 1u) = 5u;
    *recomp_memory(0x008a56d0u, 1u) = 5u;
    *recomp_memory_u32(0x00f25208u) = 24u;
    *recomp_memory_u32(0x00f099ecu) = 3u;
    press_pad(0u, 1u, 410u); /* B while watching a fight */
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 2u;
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(414u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER);
    CHECK(*recomp_memory_u32(0x008a3ca4u) == 0u); /* the session went first: no abort flag stays for a later fight */
    recomp_live_tv_close_browser();

    /* A watched match's end: role 1 and the battle task's abort flag, since the
       game drops a msg10 END unless its role is 5. A game still waiting for the
       header or first frame is let on to that task. An END before any header
       ends nothing. The viewer keeps watching the lobby. */
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(415u);
    CHECK(installed_interceptor(0x01fefe0au, join_pkt, sizeof join_pkt));
    *recomp_memory(0x00878392u, 1u) = 5u;
    *recomp_memory(0x008a56d0u, 1u) = 5u;
    *recomp_memory(0x00df5dd8u, 1u) = 7u; /* the Live scene */
    *recomp_memory_u32(0x00f25208u) = 24u;
    *recomp_memory_u32(0x00f099ecu) = 3u;
    *recomp_memory_u32(0x00f09a44u) = 4u;
    RecompLiveTvFrame end_frame;
    memset(&end_frame, 0, sizeof end_frame);
    memcpy(end_frame.kid, mock.rows[0].session.id.kid, 8u);
    end_frame.stream_kind = RECOMP_LIVE_TV_STREAM_END;
    end_frame.size = 0x19u;
    end_frame.data[0x10] = 10u;
    end_frame.data[0x14] = 0x19u;
    injected_count = 0u; /* the capture holds 16 packets */
    mock.cbs.on_frame(&end_frame, mock.cbs.user);
    CHECK(injected_count == 0u && *recomp_memory_u32(0x008a3ca4u) == 0u);
    RecompLiveTvFrame header_frame;
    memset(&header_frame, 0, sizeof header_frame);
    memcpy(header_frame.kid, mock.rows[0].session.id.kid, 8u);
    header_frame.stream_kind = RECOMP_LIVE_TV_STREAM_HEADER;
    header_frame.size = 0x1du;
    header_frame.data[0x10] = 2u;
    header_frame.data[0x14] = 0x1du;
    mock.cbs.on_frame(&header_frame, mock.cbs.user);
    injected_count = 0u;
    mock.cbs.on_frame(&end_frame, mock.cbs.user);
    CHECK(injected_count == 1u && injected_packets[0][2] == 8u && injected_packets[0][12] == 1u);
    CHECK(*recomp_memory_u32(0x008a3ca4u) == 1u);
    *recomp_memory_u32(0x00f192d4u) = 9u; /* this player's grade; the lobby page last showed none */
    *recomp_memory_u32(0x00f1ac04u) = 2u; /* still waiting for the header */
    recomp_live_tv_tick(417u);
    CHECK(*recomp_memory_u32(0x00f25a7cu) == 9u); /* no grade change to announce back in the lobby */
    CHECK(*recomp_memory_u32(0x00f1ac04u) == 0u);
    *recomp_memory_u32(0x008a3ca4u) = 0u; /* the battle task aborted */
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    recomp_live_tv_tick(418u);
    CHECK(injected_count == 1u && recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING);

    /* Leaving mid-round goes the same way, and the session goes only once the
       fight is gone and the lobby page is back. g_game_mode stays 5 after a
       fight, so the Live scene lets the match list open again. */
    *recomp_memory(0x008a56d0u, 1u) = 5u;
    *recomp_memory_u32(0x00f09a44u) = 4u;
    *recomp_memory_u32(0x00f25208u) = 24u;
    injected_count = 0u;
    const unsigned leaves_before = guest_leave_calls;
    press_pad(0u, 1u, 430u); /* B while watching a fight */
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before);
    CHECK(injected_packets[injected_count - 1u][2] == 8u && injected_packets[injected_count - 1u][12] == 1u);
    CHECK(*recomp_memory_u32(0x008a3ca4u) == 1u);
    const unsigned inj_abort = injected_count;
    recomp_live_tv_tick(431u);
    CHECK(guest_leave_calls == leaves_before);
    *recomp_memory_u32(0x008a3ca4u) = 0u; /* the battle task aborted */
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    recomp_live_tv_tick(432u);
    CHECK(guest_leave_calls == leaves_before); /* not yet on the lobby page */
    *recomp_memory_u32(0x00f25208u) = 21u;
    recomp_live_tv_tick(433u);
    CHECK(guest_leave_calls == leaves_before + 1u && injected_count == inj_abort);
    *recomp_memory_u32(0x00f09a44u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 2u;
    *recomp_memory_u32(0x00f099ecu) = 0u;
    recomp_live_tv_tick(434u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER); /* in g_game_mode 5 */
    recomp_live_tv_close_browser();
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory(0x00df5dd8u, 1u) = 0u;

    /* Malformed relayed msg10 frame (wrong subtype/size) MUST be rejected before injection. */
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(420u);
    CHECK(installed_interceptor(0x01fefe0au, join_pkt, sizeof join_pkt));
    const unsigned inj_before_bad = injected_count;
    RecompLiveTvFrame bad_frame;
    memset(&bad_frame, 0, sizeof bad_frame);
    memcpy(bad_frame.kid, mock.rows[0].session.id.kid, 8u);
    bad_frame.stream_kind = RECOMP_LIVE_TV_STREAM_FRAME;
    bad_frame.size = 0x20u; /* invalid length for subtype 4 */
    bad_frame.data[0x10] = 4u;
    bad_frame.data[0x14] = 0x20u;
    mock.cbs.on_frame(&bad_frame, mock.cbs.user);
    CHECK(injected_count == inj_before_bad);

    /* Logoff tears down the active shadow session; host-only reset does not call guest code. */
    const unsigned leaves_before_logoff = guest_leave_calls;
    recomp_live_tv_on_logoff();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_logoff + 1u);
    CHECK(recomp_live_tv_watch_kid(mock.rows[0].session.id.kid));
    recomp_live_tv_tick(440u);
    CHECK(installed_interceptor(0x01fefe0au, join_pkt, sizeof join_pkt));
    const unsigned leaves_before_reset = guest_leave_calls;
    recomp_live_tv_reset();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_reset);
}

/* 6. Fight/match-setup RB guard (never steal fighting RB macro or tear down
      a real lobby outside session_lobby) and IN_FIGHT role-4/mode-5 detection. */
static void test_fight_pad_guard_and_step_back_safety(void)
{
    reset_all();
    const uint8_t kid[8] = {0xau, 0xbu, 0xcu, 0xdu, 0xeu, 0xfu, 1u, 2u};
    memcpy(recomp_memory(0x00f21cdcu, 8u), kid, 8u);
    *recomp_memory_u32(0x00f099ecu) = 3u; /* 3 players in real lobby */
    *recomp_memory_u32(0x00f1c93cu) = 0u; /* non-host */
    recomp_live_tv_tick(100u);

    /* Put DOA2U in mode 5 / match_setup (page 24), role 2 (character select), round not live. */
    *recomp_memory(0x00878392u, 1u) = 5u; /* g_game_mode = 5 */
    *recomp_memory(0x008a56d0u, 1u) = 5u; /* g_game_mode_state = 5 */
    *recomp_memory(0x00f25208u + 0x9cu, 1u) = 1u;
    *recomp_memory(0x00f25208u + 0x96u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 24u; /* match_setup */
    *recomp_memory_u32(0x00f09a44u) = 2u;  /* role 2 (char select) */

    RecompInputGamepad pad;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u; /* RB / Black / R1 */
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 120u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 136u);

    /* Role 4 between rounds / KO (round_live == false, mode 5, page match_setup). */
    *recomp_memory_u32(0x00f09a44u) = 4u;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 160u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 176u);

    /* Active live round (role 4, timer > 0, both fighters' life > 0). */
    *recomp_memory(0x0087ae08u, 1u) = 60u;
    *recomp_memory(0x0087ae54u, 2u) = 100u;
    *recomp_memory(0x0087ae54u + 0x94u, 2u) = 100u;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 200u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);
    RecompOverlayText ov;
    recomp_live_tv_format_overlay(&ov);
    CHECK(recomp_overlay_empty(&ov));
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 216u);

    /* Host lobby-state publisher must still report IN_FIGHT between rounds (role 4, mode 5, round_live false). */
    *recomp_memory(0x0087ae08u, 1u) = 0u;
    RecompLiveTvState st;
    recomp_live_tv_read_lobby_state(&st);
    CHECK((st.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u);

    /* Programmatic step-back while on match_setup / role 4 MUST queue, never leave immediately. */
    CHECK(recomp_live_tv_request_step_back() && recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    CHECK(guest_leave_calls == 0u);
    recomp_live_tv_tick(240u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);

    /* Returning to page 21 (session_lobby) while an overlay is still open must NOT fire yet. */
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    *recomp_memory_u32(0x00f09a44u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory(0x00f25bc0u + 0x9cu, 1u) = 1u; /* live overlay shown */
    *recomp_memory(0x00f25bc0u + 0x96u, 1u) = 0u;
    *recomp_memory_u32(0x00f25bc0u) = 16u; /* voice_settings */
    recomp_live_tv_tick(260u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);

    /* Closing the overlay on session_lobby allows queued step-back to fire safely. */
    *recomp_memory(0x00f25bc0u + 0x9cu, 1u) = 0u;
    recomp_live_tv_tick(280u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_STEPPING && guest_leave_calls == 1u);

    /* Pressing RB directly while safely idle on session_lobby still steps back. */
    reset_all();
    memcpy(recomp_memory(0x00f21cdcu, 8u), kid, 8u);
    *recomp_memory_u32(0x00f099ecu) = 3u;
    *recomp_memory_u32(0x00f1c93cu) = 0u;
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory(0x00f25208u + 0x9cu, 1u) = 1u;
    *recomp_memory(0x00f25208u + 0x96u, 1u) = 0u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory_u32(0x00f09a44u) = 0u;
    recomp_live_tv_tick(100u);
    /* Active rollback blocks both RB step-back and opening the browser directly. */
    rollback_active = true;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 110u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == 0u);
    recomp_live_tv_open_browser();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 114u);
    rollback_active = false;
    /* Even in mode 21, a stale main_menu page while in a real session (or role >= 2)
       must never open the DOA TV browser or show menu RB shortcut hints. */
    *recomp_memory_u32(0x00f25208u) = 2u; /* TV_PAGE_MAIN_MENU */
    *recomp_memory_u32(0x00f09a44u) = 2u; /* role 2 (pre-match) */
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 116u));
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    recomp_live_tv_format_overlay(&ov);
    CHECK(recomp_overlay_empty(&ov));
    recomp_live_tv_open_browser();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 118u);
    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory_u32(0x00f09a44u) = 0u;
    /* Non-DOA-ONLINE modes (e.g. offline main menu = 2) must block DOA TV even with stale live pages. */
    *recomp_memory(0x00878392u, 1u) = 2u;
    *recomp_memory_u32(0x00f25208u) = 2u;
    *recomp_memory_u32(0x00f099ecu) = 0u;
    memset(recomp_memory(0x00f21cdcu, 8u), 0, 8u);
    recomp_live_tv_tick(119u);
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 120u));
    CHECK(pad.analog_buttons[4] == 255u && recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    recomp_live_tv_open_browser();
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 122u);

    /* Fighter isolation: entering a real fight (rollback active) while DOA TV was still
       WATCHING must immediately cancel DOA TV without leaving the real session, pass all
       fighting buttons (LB/RB/A/B) untouched, and hide all DOA TV UI/overlays. */
    *recomp_memory(0x00878392u, 1u) = 21u;
    CHECK(recomp_live_tv_watch_kid(kid));
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING);
    const unsigned leaves_before_fight = guest_leave_calls;
    rollback_active = true;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[1] = 255u; /* B */
    pad.analog_buttons[4] = 255u; /* RB */
    pad.analog_buttons[5] = 255u; /* LB */
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 125u));
    CHECK(pad.analog_buttons[1] == 255u && pad.analog_buttons[4] == 255u && pad.analog_buttons[5] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_fight);
    CHECK(mock.last_watch_action == RECOMP_LIVE_TV_ACTION_LEAVE);
    CHECK(!recomp_live_tv_watch_kid(kid) && recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE);
    RecompLiveTvUiSnapshot fight_snap;
    recomp_live_tv_ui_snapshot(&fight_snap);
    CHECK(fight_snap.mode == RECOMP_LIVE_TV_IDLE && !fight_snap.show_notice);
    /* Even with DOA TV viewers notified in a real lobby, no spectator overlay shows mid-fight. */
    memcpy(recomp_memory(0x00f21cdcu, 8u), kid, 8u);
    *recomp_memory_u32(0x00f099ecu) = 3u;
    RecompLiveTvNotify vn;
    memset(&vn, 0, sizeof vn);
    memcpy(vn.kid, kid, 8u);
    vn.event = RECOMP_LIVE_TV_EVENT_VIEWERS;
    vn.value = 3u;
    vn.xuid = mock.me.xuid;
    recomp_live_tv_tick(126u);
    mock.cbs.on_notify(&vn, mock.cbs.user);
    recomp_live_tv_format_overlay(&ov);
    CHECK(recomp_overlay_empty(&ov));
    /* Holding RB through the end of a fight into the first post-fight session_lobby
       frame must NOT trigger a spurious step-back edge until RB is released and pressed
       freshly. */
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory_u32(0x00f09a44u) = 0u;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u; /* still held across rollback_active -> false */
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 127u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_fight);
    rollback_active = false;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u; /* first post-fight frame with RB still held */
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 128u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_fight);
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 129u);

    /* Non-rollback fighter isolation: rollback_active == false, g_game_mode_state == 5,
       and a real lockstep fight pair including local XUID must still cancel WATCHING and
       pass fighting buttons untouched without leaving the real session. */
    CHECK(recomp_live_tv_watch_kid(kid));
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_WATCHING);
    const uint64_t opp_xuid = 0x00090000000000aaull;
    const uint32_t rec0 = 0x00f0a5a0u;
    const uint32_t rec1 = rec0 + 0x30u;
    *recomp_memory_u32(0x00f099ecu) = 2u;
    *recomp_memory_u32(0x00f192a8u) = rec0;
    *recomp_memory_u32(0x00f192a8u + 4u) = rec1;
    memcpy(recomp_memory(rec0, 8u), &mock.me.xuid, 8u);
    *recomp_memory_u32(rec0 + 0x18u) = 0x0500010au;
    *recomp_memory(rec0 + 0x2cu, 1u) = 1u;
    memcpy(recomp_memory(rec1, 8u), &opp_xuid, 8u);
    *recomp_memory_u32(rec1 + 0x18u) = 0x0600010au;
    *recomp_memory(rec1 + 0x2cu, 1u) = 0u;
    memcpy(recomp_memory(0x00f191f4u, 8u), &mock.me.xuid, 8u);
    *recomp_memory(0x00f0a548u, 1u) = 1u; /* lockstep flags bit 0 */
    memcpy(recomp_memory(0x00f1a190u, 8u), &mock.me.xuid, 8u);
    memcpy(recomp_memory(0x00f1a198u, 8u), &opp_xuid, 8u);
    *recomp_memory(0x008a56d0u, 1u) = 5u; /* g_game_mode_state = 5 */
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u; /* RB */
    CHECK(!recomp_live_tv_filter_pad(0u, &pad, 130u));
    CHECK(pad.analog_buttons[4] == 255u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_IDLE && guest_leave_calls == leaves_before_fight);
    *recomp_memory(0x008a56d0u, 1u) = 0u;
    *recomp_memory(0x00f0a548u, 1u) = 0u;
    memset(&pad, 0, sizeof pad);
    recomp_live_tv_filter_pad(0u, &pad, 131u);

    /* Safely idle on session_lobby in DOA ONLINE (mode 21): RB still steps back. */
    *recomp_memory(0x00878392u, 1u) = 21u;
    *recomp_memory_u32(0x00f25208u) = 21u;
    *recomp_memory_u32(0x00f09a44u) = 0u;
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[4] = 255u;
    CHECK(recomp_live_tv_filter_pad(0u, &pad, 132u));
    CHECK(pad.analog_buttons[4] == 0u);
    CHECK(recomp_live_tv_mode() == RECOMP_LIVE_TV_STEPPING && guest_leave_calls == leaves_before_fight + 1u);
}

int main(void)
{
    test_shadow_datagrams_and_roster();
    test_shadow_roster_skips_stale_local_xuid();
    test_lobby_list_hides_placeholder_and_viewer();
    test_browser_watch_waitlist_and_close();
    test_on_demand_publish_and_step_back();
    test_teardown_guard_direct_full_watch_and_backend_sync();
    test_join_after_match_and_lobby_exit_freeze();
    test_fight_pad_guard_and_step_back_safety();
    if (failures != 0) fprintf(stderr, "%d checks failed\n", failures);
    return failures == 0 ? 0 : 1;
}
