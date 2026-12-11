/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The parts of a Live fight's rollback session that need no game: the stop
   bit, the fight-only hash ranges, the player index, and the fight hooks over
   two fake guest pages. netplay_session.cpp and the guest's own bodies are
   stubbed here (live_fight_test_stubs, below); everything else is the real
   code the runner links. */
#include "game_state.h"
#include "kernel_abi.h"
#include "live_fight.h"
#include "live_fight_rules.h"
#include "live_session.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "live_fight_test: %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

/* --- fake guest pages --------------------------------------------------- */

/* 0xa94a70, g_pad_state: six 0x30-byte pads. */
static uint8_t pad_ram[0x10000];
/* 0xf0a540..0xf21ce4: the lockstep flags, the session player records, the
   logged-on users and the session key. */
static uint8_t session_ram[0x22000];
/* The guest stack kernel_call_guest pushes a return address onto. */
static uint8_t stack_ram[0x1000];
/* 0x875c00..0x87e000: the fight block the round start clears parts of. */
enum { FIGHT_BASE = 0x00875c00u };
static uint8_t fight_ram[0x8400];
/* 0xdf57bc: g_frontend_active_pad (0..3). */
static uint8_t frontend_active_pad;
/* 0x854de0: pending fighter stencil-shadow draw flag. */
static uint8_t stencil_shadow_flag;
/* 0x87ae30, 0x87aec4: g_match_side_setup for sides 0 and 1. */
static uint8_t side_setup[2];

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= 0x00a90000u && address + width <= 0x00aa0000u) return pad_ram + (address - 0x00a90000u);
    if (address >= 0x00f00000u && address + width <= 0x00f22000u) return session_ram + (address - 0x00f00000u);
    if (address >= 0x00001000u && address + width <= 0x00002000u) return stack_ram + (address - 0x1000u);
    if (address == 0x0087ae30u && width == 1u) return &side_setup[0];
    if (address == 0x0087aec4u && width == 1u) return &side_setup[1];
    if (address >= FIGHT_BASE && address + width <= FIGHT_BASE + sizeof fight_ram) return fight_ram + (address - FIGHT_BASE);
    if (address == 0x00df57bcu && width == 1u) return &frontend_active_pad;
    if (address == 0x00854de0u && width == 1u) return &stencil_shadow_flag;
    fprintf(stderr, "live_fight_test: guest address %08x+%zu is not in the test's pages\n", address, width);
    abort();
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

/* --- netplay_session.cpp and the guest's own bodies --------------------- */

static bool live_on;
static bool session_enabled;
static bool session_active, session_hidden, skip_hidden_draw;
static uint32_t session_frame;
static unsigned round_starts, stop_requests;
static uint32_t started_opponent;
static bool bones_clear_at_start;

static bool fight_zero(uint32_t start, uint32_t stop)
{
    for (uint32_t a = start; a < stop; ++a)
        if (fight_ram[a - FIGHT_BASE] != 0u) return false;
    return true;
}
static unsigned original_lockstep_frames, original_round_starts, original_stop_calls;
static uint32_t round_start_eax;
static unsigned lockstep_resets;
static unsigned original_seed_calls;
static uint32_t seed_batch_seen;
static unsigned original_crouch_calls;
static uint32_t crouch_return_eax;

bool recomp_netplay_session_live(void) { return live_on; }
bool recomp_netplay_session_enabled(void) { return session_enabled; }
bool recomp_live_rollback_active(void) { return session_active; }
bool recomp_live_rollback_hidden(void) { return session_hidden; }
bool recomp_live_skip_hidden_draw(void) { return skip_hidden_draw; }
uint32_t recomp_live_rollback_frame(void) { return session_frame; }
void recomp_live_round_started(uint32_t opponent_ina)
{
    ++round_starts;
    started_opponent = opponent_ina;
    bones_clear_at_start = fight_zero(0x00875c20u, 0x00877c20u);
}
void recomp_live_request_stop(void) { ++stop_requests; }

void sub_00298930(void) { ++original_lockstep_frames; }
void sub_000D1000(void)
{
    ++original_round_starts;
    recomp_runtime.registers.eax = round_start_eax;
}
void sub_00293980(void) { ++original_stop_calls; }
void sub_00127A00(void)
{
    ++original_seed_calls;
    seed_batch_seen = *recomp_memory_u32(0x00f0a560u);
}
void sub_00011810(void)
{
    ++original_crouch_calls;
    kernel_return_caller_cleanup(crouch_return_eax);
}
void sub_00294C90(void) { recomp_runtime.registers.esp += 4u; }
void sub_00295250(void) { recomp_runtime.registers.esp += 4u; }
void sub_00295720(void) { recomp_runtime.registers.esp += 4u; }

/* Stubs for the 39 hidden-draw hooks in live_fight.c. */
static unsigned hidden_draw_body_calls;
static uint32_t hidden_draw_last_body;
static uint32_t fighter_render_param3_seen;
static unsigned fighter_render_calls;
static unsigned stencil_shadow_body_calls;

#define DEFINE_HIDDEN_DRAW_STUB(hex, addr, ret_bytes) \
    void sub_##hex(void) \
    { \
        ++hidden_draw_body_calls; \
        hidden_draw_last_body = (addr); \
        recomp_runtime.registers.esp += 4u + (ret_bytes); \
    }

DEFINE_HIDDEN_DRAW_STUB(00288C00, 0x00288c00u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002890F0, 0x002890f0u, 4u)
DEFINE_HIDDEN_DRAW_STUB(00288540, 0x00288540u, 8u)
DEFINE_HIDDEN_DRAW_STUB(00288690, 0x00288690u, 8u)
DEFINE_HIDDEN_DRAW_STUB(002883D0, 0x002883d0u, 8u)
DEFINE_HIDDEN_DRAW_STUB(002880F0, 0x002880f0u, 8u)
DEFINE_HIDDEN_DRAW_STUB(002887D0, 0x002887d0u, 8u)
DEFINE_HIDDEN_DRAW_STUB(00288200, 0x00288200u, 12u)
DEFINE_HIDDEN_DRAW_STUB(0005B9C0, 0x0005b9c0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00278720, 0x00278720u, 0u)
DEFINE_HIDDEN_DRAW_STUB(0026D3E0, 0x0026d3e0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002811E0, 0x002811e0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001FAAF0, 0x001faaf0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00193A10, 0x00193a10u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001EE9C0, 0x001ee9c0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001AF520, 0x001af520u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00276830, 0x00276830u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002768A0, 0x002768a0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(0027BE10, 0x0027be10u, 8u)
DEFINE_HIDDEN_DRAW_STUB(0027C400, 0x0027c400u, 4u)
DEFINE_HIDDEN_DRAW_STUB(0005AEF0, 0x0005aef0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00063940, 0x00063940u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00063840, 0x00063840u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00276D40, 0x00276d40u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001A54A0, 0x001a54a0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001ED3A0, 0x001ed3a0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002660A0, 0x002660a0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(0025AEE0, 0x0025aee0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002878B0, 0x002878b0u, 4u)
DEFINE_HIDDEN_DRAW_STUB(00287B20, 0x00287b20u, 4u)
DEFINE_HIDDEN_DRAW_STUB(00287C20, 0x00287c20u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00287DD0, 0x00287dd0u, 4u)
DEFINE_HIDDEN_DRAW_STUB(00287F10, 0x00287f10u, 8u)
DEFINE_HIDDEN_DRAW_STUB(0026C980, 0x0026c980u, 0u)
DEFINE_HIDDEN_DRAW_STUB(002807F0, 0x002807f0u, 0u)
DEFINE_HIDDEN_DRAW_STUB(00234420, 0x00234420u, 0u)
DEFINE_HIDDEN_DRAW_STUB(001AA820, 0x001aa820u, 0u)
#undef DEFINE_HIDDEN_DRAW_STUB

void sub_0005A740(void)
{
    ++fighter_render_calls;
    fighter_render_param3_seen = *recomp_memory_u32(recomp_runtime.registers.esp + 12u);
    recomp_runtime.registers.esp += 4u;
}

void sub_000632E0(void)
{
    ++stencil_shadow_body_calls;
    recomp_runtime.registers.esp += 4u;
}

void recomp_dispatch_indirect_site(uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    (void)saved_esp;
    (void)member;
    (void)line;
    if (address == 0x002936a0u) { /* online_lockstep_reset, which restores the next start's shape */
        ++lockstep_resets;
        *recomp_memory_u32(0x00f0a734u) = 3u;
        *recomp_memory_u32(0x00f09a54u) = 1u;
    }
}

/* --- the rules --------------------------------------------------------- */

static void test_stop_bit(void)
{
    CHECK(RECOMP_LIVE_STOP_BUTTON == 0x8000u);
    CHECK(recomp_live_pad_add_stop(0x0001u) == 0x8001u);
    CHECK(recomp_live_pad_add_stop(0x8001u) == 0x8001u);
    CHECK(recomp_live_pad_mask_stop(0x8001u) == 0x0001u);
    CHECK(recomp_live_pad_mask_stop(0x7fffu) == 0x7fffu);
    /* Every other button and trigger bit survives both ways. */
    const uint16_t all = 0x7fffu;
    CHECK(recomp_live_pad_mask_stop(recomp_live_pad_add_stop(all)) == all);
    CHECK(recomp_live_pads_carry_stop(0x8000u, 0u));
    CHECK(recomp_live_pads_carry_stop(0u, 0x8000u));
    CHECK(recomp_live_pads_carry_stop(0x8000u, 0x8000u));
    CHECK(!recomp_live_pads_carry_stop(0x7fffu, 0x7fffu));
    CHECK(!recomp_live_pads_carry_stop(0u, 0u));
}

/* Virtual addresses are 10.x.y.z in network order, as guest memory holds them:
   the four octets in order. The comparison must order them as the octets
   spell, not as the host reads the word. */
static uint32_t ina(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    const uint8_t bytes[4] = {a, b, c, d};
    uint32_t value;
    memcpy(&value, bytes, sizeof value);
    return value;
}

static void test_player_index(void)
{
    const uint32_t ten_0_0_1 = ina(10u, 0u, 0u, 1u), ten_0_0_2 = ina(10u, 0u, 0u, 2u);
    CHECK(recomp_live_player_index(ten_0_0_1, ten_0_0_2) == 0u);
    CHECK(recomp_live_player_index(ten_0_0_2, ten_0_0_1) == 1u);
    /* The octet that decides is the third one here, which a host-order compare
       of the stored word would read before the first: 10.0.0.2 < 10.0.1.1. */
    const uint32_t ten_0_1_1 = ina(10u, 0u, 1u, 1u);
    CHECK(recomp_live_player_index(ten_0_0_2, ten_0_1_1) == 0u);
    CHECK(recomp_live_player_index(ten_0_1_1, ten_0_0_2) == 1u);
    /* Both sides of one fight pick different indices. */
    const uint32_t a = ina(10u, 1u, 2u, 3u), b = ina(10u, 1u, 2u, 4u);
    CHECK(recomp_live_player_index(a, b) != recomp_live_player_index(b, a));
}

static void test_hash_ranges(void)
{
    RecompRamRange ignored[RECOMP_SNAPSHOT_HASH_RANGES];
    const size_t count = recomp_live_hash_ignored(ignored, RECOMP_SNAPSHOT_HASH_RANGES);
    CHECK(count > 5u);
    const RecompRamRange kept[] = {
        {0x00863a8cu, 0x0087d56cu},
        {0x0087d570u, 0x0087f53cu},
        {0x008a3968u, 0x008a396cu},
        {0x008a5768u, 0x008a612cu},
    };
    const size_t kept_count = sizeof kept / sizeof *kept;
    size_t kept_bytes = 0u, outside = 0u;
    for (size_t i = 0u; i < kept_count; ++i) kept_bytes += kept[i].stop - kept[i].start;
    /* Sorted and disjoint; every byte outside the fight is ignored. */
    for (size_t i = 0u; i < count; ++i) {
        CHECK(ignored[i].stop > ignored[i].start);
        if (i > 0u) CHECK(ignored[i].start >= ignored[i - 1u].stop);
        bool inside = false;
        for (size_t k = 0u; k < kept_count; ++k)
            inside = inside || (ignored[i].start >= kept[k].start && ignored[i].stop <= kept[k].stop);
        if (!inside) outside += ignored[i].stop - ignored[i].start;
    }
    CHECK(outside + kept_bytes == RECOMP_XBOX_RAM_SIZE);
    /* Frames since boot, what a player's widescreen and 5.1 choices change,
       each side's own pause menu and what the menu demo scenes leave behind
       stay out; the fighters, their bones, the round timer, the match's life
       and tag settings, the bytes the fight reads beside the demo's state, and
       the random numbers stay in. */
    static const struct { uint32_t address; bool skipped; } probes[] = {
        {0x0087d56cu, true}, {0x00877c6cu, true}, {0x00879bf8u, true}, {0x00879c10u, true},
        {0x0087a93cu, true}, {0x0087d360u, true}, {0x0087d39cu, true}, {0x0087f538u, true},
        {0x00878390u, true}, {0x0087ae02u, true}, /* the pause menu's player and open flag */
        {0x00878391u, false}, {0x0087ae03u, false}, /* the bytes after them stay in */
        {0x00878392u, false}, {0x00878393u, true}, {0x00878394u, false}, /* g_game_mode stays, g_language skips */
        {0x008783a0u, true}, {0x008783a1u, true}, {0x008783a2u, false}, /* battle_round_end write-only */
        {0x00877c98u, true}, {0x00877c99u, true}, {0x00877c9au, false}, /* battle_round_end write-only */
        {0x00877ca8u, true}, {0x00877cabu, true}, {0x00877cacu, false}, /* g_launch_info_result */
        {0x00877cb5u, true}, {0x00877cb4u, false}, /* offline 1P write-only */
        {0x00879c58u, true}, {0x00879c59u, false}, /* g_continue_countdown */
        {0x00879cf0u, true}, {0x0087a8efu, true}, {0x0087a8f0u, false}, /* g_launch_data */
        {0x0087cfc0u, true}, {0x0087d0c7u, true}, {0x0087d0c8u, false}, /* dynamic allocator/model pointers */
        {0x0087d22cu, true}, {0x0087d22du, false}, /* g_hud_stage_flash */
        {0x0087d230u, true}, {0x0087d233u, true}, {0x0087d234u, false}, /* g_launch_data_type */
        {0x0087d3ecu, true}, {0x0087d3edu, false}, /* g_tag_stage_rotation_index */
        {0x0087d3f0u, true}, {0x0087d3ffu, true}, {0x0087d400u, false}, /* offline ladder/view-cone/scores */
        {0x0087d48cu, true}, {0x0087d48du, false}, /* g_team_stage_rotation_index */
        {0x0087f534u, true}, {0x0087f537u, true}, {0x0087f53bu, true}, {0x0087f530u, false}, /* demo manager */
        {0x00863a8cu, false}, {0x008a3968u, false}, {0x008a5768u, false},
        {0x00876050u, false}, {0x00877c9cu, false}, {0x0087d498u, false}, {0x0087d49du, false},
        {0x0087d5a4u, false}, {0x0087d63cu, false}, {0x0087f51du, false}, {0x00877ca4u, true}, {0x00877ca6u, false},
        {0x008785f0u, true}, {0x00877c78u, true}, {0x00877cd8u, true}, {0x0087d128u, true}, {0x0087d23au, true},
        {0x0087d324u, true}, {0x0087d32eu, true}, {0x0087d3b5u, true}, {0x0087d3b7u, false}, {0x0087d35au, true}, {0x0087f450u, true},
        {0x0087d580u, true}, {0x0087f2b0u, true}, {0x0087f50cu, true}, {0x0087bfa0u, true},
        {0x00879bf0u, true}, {0x00879bf1u, false}, {0x008783b5u, true}, {0x008783b6u, false},
        {0x0087d40cu, true}, {0x0087d44cu, true}, {0x0087d480u, false},
        {0x008783a9u, true}, {0x008783a8u, false}, {0x0087cfa4u, true}, {0x0087cfa5u, true}, {0x0087cfa6u, false},
        {0x00878392u, false}, {0x00878393u, true}, {0x00878394u, false}, /* g_language bounds */
        {0x00879cefu, false}, {0x00879cf0u, true}, {0x0087a8efu, true}, {0x0087a8f0u, false}, /* g_launch_data bounds */
    };
    for (size_t p = 0u; p < sizeof probes / sizeof *probes; ++p) {
        bool skipped = false;
        for (size_t i = 0u; i < count; ++i)
            skipped = skipped || (ignored[i].start <= probes[p].address && ignored[i].stop > probes[p].address);
        CHECK(skipped == probes[p].skipped);
    }
    /* A buffer that cannot hold the ranges says so instead of overflowing. */
    CHECK(recomp_live_hash_ignored(ignored, count - 1u) == 0u);
    CHECK(recomp_live_hash_ignored(NULL, RECOMP_SNAPSHOT_HASH_RANGES) == 0u);
}

/* The check hashes the fight's pages directly; it must equal the sum over a
   whole-RAM snapshot with the ignored ranges read as zero, bit for bit. */
static void test_hash_kept_matches_ignored(void)
{
    uint8_t *ram = malloc(RECOMP_XBOX_RAM_SIZE);
    CHECK(ram != NULL);
    if (ram == NULL) return;
    uint64_t x = 0x9e3779b97f4a7c15u;
    for (size_t i = 0u; i < RECOMP_XBOX_RAM_SIZE; i += 8u) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        memcpy(ram + i, &x, sizeof x);
    }
    RecompRamRange ignored[RECOMP_SNAPSHOT_HASH_RANGES];
    const size_t count = recomp_live_hash_ignored(ignored, RECOMP_SNAPSHOT_HASH_RANGES);
    const RecompRamRange *kept, *own;
    size_t kept_count, own_count;
    recomp_live_hash_spans(&kept, &kept_count, &own, &own_count);
    CHECK(kept_count == 4u && own_count + kept_count + 1u >= count);
    RecompGuestSnapshots snapshots;
    uint64_t slow = 0u, fast = 1u;
    CHECK(recomp_snapshots_init(&snapshots, ram, RECOMP_XBOX_RAM_SIZE, false, 1u));
    CHECK(recomp_snapshots_hash(&snapshots, ignored, count, &slow));
    CHECK(recomp_snapshots_hash_ranges(ram, RECOMP_XBOX_RAM_SIZE, kept, kept_count, own, own_count, &fast));
    CHECK(slow == fast);
    /* A byte in an ignored range or outside the fight changes neither; a kept byte changes both. */
    ram[0x00877c24u] ^= 1u;
    ram[0x00878393u] ^= 1u; /* g_language */
    ram[0x008783a0u] ^= 5u; /* battle_round_end write-only */
    ram[0x00879cf0u] ^= 1u; /* g_launch_data */
    ram[0x0087cfc0u] ^= 1u; /* dynamic allocator pointer table */
    ram[0x0087d22cu] ^= 1u; /* g_hud_stage_flash */
    ram[0x0087f537u] ^= 1u; /* demo scene manager */
    ram[0x00900000u] ^= 1u;
    CHECK(recomp_snapshots_hash_ranges(ram, RECOMP_XBOX_RAM_SIZE, kept, kept_count, own, own_count, &fast) &&
        fast == slow);
    ram[0x00863a8cu] ^= 1u;
    CHECK(recomp_snapshots_hash_ranges(ram, RECOMP_XBOX_RAM_SIZE, kept, kept_count, own, own_count, &fast) &&
        fast != slow);
    recomp_snapshots_free(&snapshots);
    free(ram);
}

static void test_window(void)
{
    CHECK(recomp_live_window(true, false, 0u) == 0u);
    CHECK(recomp_live_window(true, false, 9u) == 0u);
    CHECK(recomp_live_window(true, false, 10u) == RECOMP_ROLLBACK_WINDOW);
    CHECK(recomp_live_window(true, false, 11u) == RECOMP_ROLLBACK_WINDOW);
    CHECK(recomp_live_window(false, false, 10u) == 0u);
    CHECK(recomp_live_window(false, false, 600u) == 0u);
    /* A save-writing Live page over the fight closes the window at any frame,
       so the profile write runs on confirmed pads; it opens again when the page
       is gone. */
    CHECK(recomp_live_window(true, true, 10u) == 0u);
    CHECK(recomp_live_window(true, true, 600u) == 0u);
    CHECK(recomp_live_window(false, true, 600u) == 0u);
    CHECK(recomp_live_window(true, false, 601u) == RECOMP_ROLLBACK_WINDOW);
}

/* --- the session's ends ------------------------------------------------ */

/* A desync, the other player's timeout, a failed rewind or their goodbye: a Live
   fight hands the fight back to the game and keeps the runner alive, while every
   other session stops it, as before. */
static unsigned told_opponent, told_leaving, stopped, handed_back;
static char ended_stop[48];

static void end_tell(void *context, RecompLiveEnd end)
{
    (void)context;
    ++told_opponent;
    if (recomp_live_end_leaves(end)) ++told_leaving;
}

static void end_stop(void *context, const char *stop_id)
{
    (void)context;
    ++stopped;
    snprintf(ended_stop, sizeof ended_stop, "%s", stop_id);
}

static void end_hand_back(void *context, const char *stop_id)
{
    (void)context;
    ++handed_back;
    snprintf(ended_stop, sizeof ended_stop, "%s", stop_id);
}

static void reset_end(void)
{
    told_opponent = told_leaving = stopped = handed_back = 0u;
    ended_stop[0] = '\0';
}

static void test_session_ends(void)
{
    const RecompLiveEndOps ops = {NULL, end_tell, end_stop, end_hand_back};

    /* The stop ids stay netplay's own, so a failure is named the same either way. */
    CHECK(strcmp(recomp_live_end_stop_id(RECOMP_LIVE_END_DESYNC), "rollback:desync") == 0);
    CHECK(strcmp(recomp_live_end_stop_id(RECOMP_LIVE_END_TIMEOUT), "rollback:peer-timeout") == 0);
    CHECK(strcmp(recomp_live_end_stop_id(RECOMP_LIVE_END_REWIND), "rollback:unrestorable") == 0);
    CHECK(strcmp(recomp_live_end_stop_id(RECOMP_LIVE_END_PEER_LEFT), "rollback:peer-left") == 0);
    CHECK(strcmp(recomp_live_end_stop_id(RECOMP_LIVE_END_SAVE), "rollback:save-mispredicted") == 0);
    /* A failed session's goodbye names its end as 1 + the end; 0 is an older runner's. */
    CHECK(strcmp(recomp_live_end_reason_id(1u + RECOMP_LIVE_END_REWIND), "rollback:unrestorable") == 0);
    CHECK(strcmp(recomp_live_end_reason_id(1u + RECOMP_LIVE_END_SAVE), "rollback:save-mispredicted") == 0);
    CHECK(strcmp(recomp_live_end_reason_id(1u + RECOMP_LIVE_END_DESYNC), "rollback:desync") == 0);
    CHECK(strcmp(recomp_live_end_reason_id(0u), "reason unknown") == 0);
    CHECK(strcmp(recomp_live_end_reason_id(2u + RECOMP_LIVE_END_SAVE), "reason unknown") == 0);

    /* A Live timeout ends quietly with no runner stop: the opponent hears this side
       once, and the fight goes back to the game. */
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_TIMEOUT, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 1u && told_leaving == 1u);
    CHECK(strcmp(ended_stop, "rollback:peer-timeout") == 0);

    /* A desync and a failed rewind end the same way, but tell the other runner that
       only the session failed: both games stay in the match on their own lockstep. */
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_DESYNC, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 1u && told_leaving == 0u);
    CHECK(strcmp(ended_stop, "rollback:desync") == 0);
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_REWIND, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 1u && told_leaving == 0u);
    CHECK(strcmp(ended_stop, "rollback:unrestorable") == 0);

    /* The runner that hears that failure ends the same way, with no answer. */
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_PEER_ENDED, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 0u);
    CHECK(strcmp(ended_stop, "rollback:peer-ended") == 0);

    /* Only a lost player ends the game's own session, on both sides alike: a desync
       found by one runner alone must not drop the match from the other's game. */
    CHECK(recomp_live_end_leaves(RECOMP_LIVE_END_TIMEOUT));
    CHECK(recomp_live_end_leaves(RECOMP_LIVE_END_PEER_LEFT));
    CHECK(!recomp_live_end_leaves(RECOMP_LIVE_END_DESYNC));
    CHECK(!recomp_live_end_leaves(RECOMP_LIVE_END_REWIND));
    CHECK(!recomp_live_end_leaves(RECOMP_LIVE_END_PEER_ENDED));

    /* The other runner's goodbye (netplay.c sets peer_left; live_transport_test pins it
       crossing the route) ends a Live session at once, with no answer: they are gone. */
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_PEER_LEFT, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 0u);
    CHECK(strcmp(ended_stop, "rollback:peer-left") == 0);

    /* Any other session still stops the runner, with the same stop id. */
    reset_end();
    CHECK(!recomp_live_end_session(false, RECOMP_LIVE_END_TIMEOUT, &ops));
    CHECK(stopped == 1u && handed_back == 0u && told_opponent == 0u);
    CHECK(strcmp(ended_stop, "rollback:peer-timeout") == 0);
    reset_end();
    CHECK(!recomp_live_end_session(false, RECOMP_LIVE_END_DESYNC, &ops));
    CHECK(stopped == 1u && handed_back == 0u);
    CHECK(strcmp(ended_stop, "rollback:desync") == 0);
    reset_end();
    CHECK(!recomp_live_end_session(false, RECOMP_LIVE_END_REWIND, &ops));
    CHECK(stopped == 1u && handed_back == 0u);
    CHECK(strcmp(ended_stop, "rollback:unrestorable") == 0);

    /* A profile write on a mispredicted frame cannot be taken back: a Live fight
       hands back to the game and keeps the runner alive; a Loopback session
       (not Live) still stops it. */
    reset_end();
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_SAVE, &ops));
    CHECK(stopped == 0u && handed_back == 1u && told_opponent == 1u);
    CHECK(strcmp(ended_stop, "rollback:save-mispredicted") == 0);
    reset_end();
    CHECK(!recomp_live_end_session(false, RECOMP_LIVE_END_SAVE, &ops));
    CHECK(stopped == 1u && handed_back == 0u && told_opponent == 0u);
    CHECK(strcmp(ended_stop, "rollback:save-mispredicted") == 0);

    /* Missing ops end nothing and crash nothing. */
    CHECK(!recomp_live_end_session(false, RECOMP_LIVE_END_TIMEOUT, NULL));
    CHECK(recomp_live_end_session(true, RECOMP_LIVE_END_TIMEOUT, NULL));
}

/* --- the fight hooks --------------------------------------------------- */

static uint8_t *pad(uint32_t slot)
{
    return recomp_memory(0x00a94a70u + slot * 0x30u, 0x30u);
}

static void reset_guest(void)
{
    memset(pad_ram, 0, sizeof pad_ram);
    memset(session_ram, 0, sizeof session_ram);
    frontend_active_pad = 0u;
    memset(side_setup, 0, sizeof side_setup);
    recomp_runtime.registers.esp = 0x1004u;
}

static void test_lookup(void)
{
    /* Offline: neither Live lockstep nor hidden-draw skip hooks bind. */
    live_on = false;
    session_enabled = false;
    CHECK(recomp_live_fight_lookup(0x00298930u) == NULL);
    CHECK(recomp_live_fight_lookup(0x000d1000u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00293980u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00127a00u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00011810u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00288c00u) == NULL);
    CHECK(recomp_live_fight_lookup(0x0005a740u) == NULL);
    CHECK(recomp_live_fight_lookup(0x000632e0u) == NULL);

    /* Loopback (session enabled, Live off): Live lockstep stays NULL while
       hidden-draw hooks bind so RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW=1 works. */
    session_enabled = true;
    CHECK(recomp_live_fight_lookup(0x00298930u) == NULL);
    CHECK(recomp_live_fight_lookup(0x000d1000u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00293980u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00293a60u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00293a90u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00127a00u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00011810u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00288c00u) != NULL);
    CHECK(recomp_live_fight_lookup(0x0005a740u) != NULL);
    CHECK(recomp_live_fight_lookup(0x000632e0u) != NULL);

    /* Live: both Live lockstep and hidden-draw hooks bind; do-not-skip
       boundaries stay unbound. */
    live_on = true;
    CHECK(recomp_live_fight_lookup(0x00298930u) != NULL);
    CHECK(recomp_live_fight_lookup(0x000d1000u) != NULL);
    CHECK(recomp_live_fight_lookup(0x00293980u) != NULL);
    CHECK(recomp_live_fight_lookup(0x00127a00u) != NULL);
    CHECK(recomp_live_fight_lookup(0x00011810u) != NULL);
    CHECK(recomp_live_fight_lookup(0x00298931u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00288a00u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00288aa0u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00288e40u) == NULL);
    CHECK(recomp_live_fight_lookup(0x0005b490u) == NULL);
    CHECK(recomp_live_fight_lookup(0x000ae300u) == NULL);
    CHECK(recomp_live_fight_lookup(0x00281e00u) == NULL);
    CHECK(recomp_live_fight_lookup(0x000b0600u) == NULL);
    /* draw_mesh_chunk: the shared leaf under every model draw, bound by
       game_render_state.c, so its callers decide what skips. */
    CHECK(recomp_live_fight_lookup(0x00287000u) == NULL);
    /* fighter_strip_vertex_copy, called by fighter_render_task, which keeps
       simulating cloth/hair/strands on hidden frames; the copy may feed it. */
    CHECK(recomp_live_fight_lookup(0x0004e390u) == NULL);
}

static void test_hidden_draw_skips(void)
{
    static const struct {
        uint32_t address;
        uint32_t ret_bytes;
    } pure_skips[] = {
        {0x00288c00u, 0u},
        {0x002890f0u, 4u},
        {0x00288540u, 8u},
        {0x00288690u, 8u},
        {0x002883d0u, 8u},
        {0x002880f0u, 8u},
        {0x002887d0u, 8u},
        {0x00288200u, 12u},
        {0x0005b9c0u, 0u},
        {0x00278720u, 0u},
        {0x0026d3e0u, 0u},
        {0x002811e0u, 0u},
        {0x001faaf0u, 0u},
        {0x00193a10u, 0u},
        {0x001ee9c0u, 0u},
        {0x001af520u, 0u},
        {0x00276830u, 0u},
        {0x002768a0u, 0u},
        {0x0027be10u, 8u},
        {0x0027c400u, 4u},
        {0x0005aef0u, 0u},
        {0x00063940u, 0u},
        {0x00063840u, 0u},
        {0x00276d40u, 0u},
        {0x001a54a0u, 0u},
        {0x001ed3a0u, 0u},
        {0x002660a0u, 0u},
        {0x0025aee0u, 0u},
        {0x002878b0u, 4u},
        {0x00287b20u, 4u},
        {0x00287c20u, 0u},
        {0x00287dd0u, 4u},
        {0x00287f10u, 8u},
        {0x0026c980u, 0u},
        {0x002807f0u, 0u},
        {0x00234420u, 0u},
        {0x001aa820u, 0u},
    };

    reset_guest();
    live_on = false;
    session_enabled = true;

    for (size_t i = 0u; i < sizeof pure_skips / sizeof pure_skips[0]; ++i) {
        const RecompFunction hook = recomp_live_fight_lookup(pure_skips[i].address);
        CHECK(hook != NULL);
        if (hook == NULL) continue;

        /* Passthrough when not skipping calls the lifted body. */
        skip_hidden_draw = false;
        hidden_draw_body_calls = 0u;
        hidden_draw_last_body = 0u;
        recomp_runtime.registers.esp = 0x1040u;
        hook();
        CHECK(hidden_draw_body_calls == 1u);
        CHECK(hidden_draw_last_body == pure_skips[i].address);
        CHECK(recomp_runtime.registers.esp == 0x1040u + 4u + pure_skips[i].ret_bytes);

        /* Skip when hidden bypasses the body and cleans exact RET N bytes. */
        skip_hidden_draw = true;
        recomp_runtime.registers = (RecompRegisters){1u, 2u, 3u, 4u, 5u, 6u, 7u, 0x1040u};
        hook();
        CHECK(hidden_draw_body_calls == 1u);
        CHECK(recomp_runtime.registers.esp == 0x1040u + 4u + pure_skips[i].ret_bytes);
        CHECK(recomp_runtime.registers.eax == 1u && recomp_runtime.registers.ecx == 2u &&
            recomp_runtime.registers.edx == 3u && recomp_runtime.registers.ebx == 4u &&
            recomp_runtime.registers.esi == 5u && recomp_runtime.registers.edi == 6u &&
            recomp_runtime.registers.ebp == 7u);
    }

    /* fighter_render_task (0x0005a740): Option A ORs 0x8000 into param_3 (esp + 12)
       during the call and restores the caller's stack slot afterward. */
    {
        const RecompFunction render_task = recomp_live_fight_lookup(0x0005a740u);
        CHECK(render_task != NULL);
        if (render_task != NULL) {
            const uint32_t orig_options = 0x00000123u;
            skip_hidden_draw = false;
            fighter_render_calls = 0u;
            fighter_render_param3_seen = 0u;
            recomp_runtime.registers.esp = 0x1040u;
            *recomp_memory_u32(0x1040u + 12u) = orig_options;
            render_task();
            CHECK(fighter_render_calls == 1u);
            CHECK(fighter_render_param3_seen == orig_options);
            CHECK(*recomp_memory_u32(0x1040u + 12u) == orig_options);
            CHECK(recomp_runtime.registers.esp == 0x1044u);

            skip_hidden_draw = true;
            recomp_runtime.registers.esp = 0x1040u;
            *recomp_memory_u32(0x1040u + 12u) = orig_options;
            render_task();
            CHECK(fighter_render_calls == 2u);
            CHECK(fighter_render_param3_seen == (orig_options | 0x8000u));
            CHECK(*recomp_memory_u32(0x1040u + 12u) == orig_options);
            CHECK(recomp_runtime.registers.esp == 0x1044u);
        }
    }

    /* fighter_stencil_shadow_draw_hook (0x000632e0): clears u8[0x00854de0] = 0 on skip. */
    {
        const RecompFunction stencil = recomp_live_fight_lookup(0x000632e0u);
        CHECK(stencil != NULL);
        if (stencil != NULL) {
            skip_hidden_draw = false;
            stencil_shadow_body_calls = 0u;
            stencil_shadow_flag = 1u;
            recomp_runtime.registers.esp = 0x1040u;
            stencil();
            CHECK(stencil_shadow_body_calls == 1u);
            CHECK(stencil_shadow_flag == 1u);
            CHECK(recomp_runtime.registers.esp == 0x1044u);

            skip_hidden_draw = true;
            stencil_shadow_flag = 1u;
            recomp_runtime.registers.esp = 0x1040u;
            stencil();
            CHECK(stencil_shadow_body_calls == 1u);
            CHECK(stencil_shadow_flag == 0u);
            CHECK(recomp_runtime.registers.esp == 0x1044u);
        }
    }

    skip_hidden_draw = false;
}

static void test_should_crouch_after_move(void)
{
    reset_guest();
    live_on = true;
    const RecompFunction crouch = recomp_live_fight_lookup(0x00011810u);
    CHECK(crouch != NULL);
    if (crouch == NULL) return;
    original_crouch_calls = 0u;
    crouch_return_eax = 1u;

    /* Outside a Live rollback session the game's own body runs even when
       g_match_side_setup is 0 (CPU fighters in offline modes). */
    session_active = false;
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 1u;
    crouch();
    CHECK(original_crouch_calls == 1u);
    CHECK(recomp_runtime.registers.eax == 1u);
    CHECK(recomp_runtime.registers.esp == 0x1008u);

    /* Inside a Live rollback session, a human side still runs the input-ring
       check in the original body. */
    session_active = true;
    side_setup[0] = 1u;
    side_setup[1] = 1u;
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 0u;
    crouch();
    CHECK(original_crouch_calls == 2u);
    CHECK(recomp_runtime.registers.eax == 1u);
    CHECK(recomp_runtime.registers.esp == 0x1008u);

    /* Once battle_state_round_result clears g_match_side_setup at match end,
       both sides return 0 instead of falling into unsynced CRT _rand(). */
    side_setup[0] = 0u;
    side_setup[1] = 0u;
    for (uint32_t side = 0u; side < 2u; ++side) {
        recomp_runtime.registers.eax = 0xdeadbeefu;
        recomp_runtime.registers.esp = 0x1004u;
        *recomp_memory_u32(0x1008u) = side;
        crouch();
        CHECK(original_crouch_calls == 2u);
        CHECK(recomp_runtime.registers.eax == 0u);
        CHECK(recomp_runtime.registers.esp == 0x1008u);
    }

    /* An out-of-range side index falls back safely without reading past the
       two side flags. */
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 2u;
    crouch();
    CHECK(original_crouch_calls == 3u);
    CHECK(recomp_runtime.registers.eax == 1u);
    CHECK(recomp_runtime.registers.esp == 0x1008u);
}

/* The fight seed must not depend on how many lockstep batches this side had
   exchanged when the scene reached the seeding call: across two peers that
   count differs and every fight desyncs at its first check. */
static void test_seed_random(void)
{
    reset_guest();
    live_on = true;
    const RecompFunction seed = recomp_live_fight_lookup(0x00127a00u);
    CHECK(seed != NULL);
    if (seed == NULL) return;
    *recomp_memory_u32(0x00f0a560u) = 7u; /* g_lockstep_batch */
    seed_batch_seen = 0xffffffffu;
    seed();
    CHECK(original_seed_calls == 1u);
    CHECK(seed_batch_seen == 0u);
    CHECK(*recomp_memory_u32(0x00f0a560u) == 7u);
}

/* game_mode_match_update reseeds from these each frame from batch 10 on; a
   session starts both sides' batches at 0. */
static void test_seed_inputs_and_batch_reset(void)
{
    reset_guest();
    *recomp_memory_u32(0x00f21cdcu) = 0x11111111u; /* session key */
    *recomp_memory_u32(0x00f21ce0u) = 0x22222222u;
    *recomp_memory_u32(0x00f09b88u) = 0x33333333u; /* lockstep token */
    *recomp_memory_u32(0x00f0a560u) = 29u;         /* g_lockstep_batch */
    const uint32_t match_seq = 0x77665544u;
    memcpy(recomp_memory(0x00f19a57u, 4u), &match_seq, 4u); /* g_online_match_seq, unaligned */
    RecompLiveSeedInputs in = recomp_live_seed_inputs();
    CHECK(in.key0 == 0x11111111u && in.key1 == 0x22222222u && in.token == 0x33333333u);
    CHECK(in.batch == 29u && in.match_seq == 0x77665544u);
    recomp_live_reset_lockstep_batch();
    CHECK(*recomp_memory_u32(0x00f0a560u) == 0u);
    in = recomp_live_seed_inputs();
    CHECK(in.batch == 0u && in.key0 == 0x11111111u && in.match_seq == 0x77665544u);
}

static void test_lockstep_frame(void)
{
    reset_guest();
    live_on = true;
    const RecompFunction frame = recomp_live_fight_lookup(0x00298930u);
    CHECK(frame != NULL);
    if (frame == NULL) return;

    /* Outside a session the game's own lockstep runs. */
    session_active = false;
    frame();
    CHECK(original_lockstep_frames == 1u);
    CHECK(*(uint32_t *)recomp_memory(0x00f0a560u, 4u) == 0u);

    /* In one, both session pads become the virtual pad slots. */
    session_active = true;
    for (unsigned i = 0u; i < 0x30u; ++i) {
        pad(0u)[i] = (uint8_t)(0x10u + i);
        pad(1u)[i] = (uint8_t)(0x80u + i);
    }
    *(uint32_t *)recomp_memory(0x00f0a540u, 4u) = 7u; /* stalled */
    *(uint32_t *)recomp_memory(0x00f0a560u, 4u) = 41u; /* batch */
    recomp_runtime.registers.esp = 0x1004u;
    frame();
    CHECK(original_lockstep_frames == 1u);
    CHECK(memcmp(pad(5u), pad(0u), 0x30u) == 0);
    CHECK(memcmp(pad(6u), pad(1u), 0x30u) == 0);
    CHECK(*(uint32_t *)recomp_memory(0x00f0a540u, 4u) == 0u);
    CHECK(*(uint32_t *)recomp_memory(0x00f0a560u, 4u) == 42u);
    CHECK(recomp_runtime.registers.esp == 0x1008u); /* cdecl: the caller's arguments stay */

    /* Guest port 0 is this console's own controller and port 1 the opponent's on both
       sides (netplay_session.cpp): whichever fighter this is, nothing swaps. */
    CHECK(memcmp(pad(5u), pad(6u), 0x30u) != 0);
    /* The pause menu's port stays this console's own: the copy never writes ports 0 and 1. */
    for (unsigned i = 0u; i < 0x30u; ++i) {
        CHECK(pad(0u)[i] == (uint8_t)(0x10u + i));
        CHECK(pad(1u)[i] == (uint8_t)(0x80u + i));
    }

    /* A player who entered Live on another port (g_frontend_active_pad = 2) keeps their own
       controller on port 2 and gets the opponent on port 0. */
    frontend_active_pad = 2u;
    for (unsigned i = 0u; i < 0x30u; ++i) {
        pad(2u)[i] = (uint8_t)(0x40u + i);
        pad(0u)[i] = (uint8_t)(0xc0u + i);
    }
    memset(pad(5u), 0, 0x30u);
    memset(pad(6u), 0, 0x30u);
    recomp_runtime.registers.esp = 0x1004u;
    frame();
    CHECK(memcmp(pad(5u), pad(2u), 0x30u) == 0);
    CHECK(memcmp(pad(6u), pad(0u), 0x30u) == 0);
    frontend_active_pad = 0u;
}

/* Up to 7 frames the game's own shape stays; past that the frames per batch
   grow so the batches stay within what an older peer and the ring accept,
   and the first pad of a batch still has the frames asked for to arrive. */
static void test_lockstep_shape(void)
{
    static const struct { int32_t asked; uint32_t frames, delay; } cases[] = {
        {-1, 1u, 2u}, {1, 1u, 2u}, {2, 1u, 2u}, {3, 1u, 3u}, {7, 1u, 7u},
        {8, 2u, 5u}, {11, 2u, 6u}, {13, 2u, 7u}, {14, 3u, 6u}, {19, 3u, 7u},
        {20, 4u, 6u}, {25, 4u, 7u}, {40, 4u, 7u},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof *cases; ++i) {
        uint32_t frames = 0u, delay = 0u;
        recomp_live_lockstep_shape(cases[i].asked, &frames, &delay);
        CHECK(frames == cases[i].frames);
        CHECK(delay == cases[i].delay);
    }
    for (int32_t asked = 2; asked <= 25; ++asked) {
        uint32_t frames = 0u, delay = 0u;
        recomp_live_lockstep_shape(asked, &frames, &delay);
        CHECK(frames >= 1u && frames <= 4u && delay >= 2u && delay <= 7u);
        CHECK((int32_t)(delay * frames - (frames - 1u)) >= asked);
    }

    /* The hooks store the shape for the next lockstep start, in the game's
       call order: the delay, then 1 frame a batch. 305 ms asks for 11. */
    reset_guest();
    live_on = true;
    const RecompFunction set_delay = recomp_live_fight_lookup(0x00293a60u);
    const RecompFunction set_frames = recomp_live_fight_lookup(0x00293a90u);
    CHECK(set_delay != NULL && set_frames != NULL);
    if (set_delay == NULL || set_frames == NULL) return;
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 11u;
    set_delay();
    CHECK(recomp_runtime.registers.esp == 0x1008u);
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 1u;
    set_frames();
    CHECK(recomp_runtime.registers.esp == 0x1008u);
    CHECK(*recomp_memory_u32(0x00f0a734u) == 6u);
    CHECK(*recomp_memory_u32(0x00f09a54u) == 2u);
    /* 50 ms asks for 3: the game's own shape. */
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 3u;
    set_delay();
    recomp_runtime.registers.esp = 0x1004u;
    *recomp_memory_u32(0x1008u) = 1u;
    set_frames();
    CHECK(*recomp_memory_u32(0x00f0a734u) == 3u);
    CHECK(*recomp_memory_u32(0x00f09a54u) == 1u);
}

static void test_request_stop(void)
{
    reset_guest();
    live_on = true;
    const RecompFunction stop = recomp_live_fight_lookup(0x00293980u);
    CHECK(stop != NULL);
    if (stop == NULL) return;

    session_active = false;
    stop();
    CHECK(original_stop_calls == 1u);
    CHECK(stop_requests == 0u);

    session_active = true;
    session_hidden = false;
    recomp_runtime.registers.esp = 0x1004u;
    stop();
    CHECK(original_stop_calls == 1u);
    CHECK(stop_requests == 1u);
    CHECK(recomp_runtime.registers.esp == 0x1008u);

    /* netplay_session.cpp drops the request in a hidden frame; the hook still passes it on. */
    session_hidden = true;
    recomp_runtime.registers.esp = 0x1004u;
    stop();
    CHECK(stop_requests == 2u);
}

static void test_stop_lockstep(void)
{
    reset_guest();
    lockstep_resets = 0u;
    *recomp_memory_u32(0x00f0a734u) = 6u;
    *recomp_memory_u32(0x00f09a54u) = 2u;
    recomp_live_stop_lockstep();
    CHECK(lockstep_resets == 1u);
    /* The next start keeps the shape the last setter chose, as after the game's own stop. */
    CHECK(*recomp_memory_u32(0x00f0a734u) == 6u);
    CHECK(*recomp_memory_u32(0x00f09a54u) == 2u);
    CHECK(recomp_runtime.registers.esp == 0x1004u); /* kernel_call_guest restores ESP */
}

/* The session player records: g_session_player_record_ptrs 0xf192a8, records
   at g_session_player_records 0xf0a5a0, sockaddr sin_addr at +0x18, XUID at
   +0, the local mark at +0x2c. */
enum {
    RECORD_BYTES = 0x30,
    RECORD_A = 0x00f0a5a0u,
    RECORD_B = 0x00f0a5d0u,
    RECORD_C = 0x00f0a600u,
    RECORD_D = 0x00f0a630u,
    USERS = 0x00f1cba8u,
    PLAYER_COUNT = 0x00f099ecu,
    LOCAL_XUID = 0x00f191f4u,
    LOCKSTEP_FLAGS = 0x00f0a548u,
    LOCKSTEP_PLAYER0 = 0x00f1a190u,
    LOCKSTEP_PLAYER1 = 0x00f1a198u,
};

static void set_member(uint32_t record, uint64_t xuid, uint32_t ina, bool local_mark)
{
    memcpy(recomp_memory(record, 8u), &xuid, 8u);
    memcpy(recomp_memory(record + 0x18u, 4u), &ina, 4u);
    *recomp_memory(record + 0x2cu, 1u) = local_mark ? 1u : 0u;
}

static void set_slots(uint32_t first, uint32_t second)
{
    memcpy(recomp_memory(0x00f192a8u, 4u), &first, 4u);
    memcpy(recomp_memory(0x00f192acu, 4u), &second, 4u);
}

static void test_fight_pair(void)
{
    const uint64_t me = 0x0009000000000001ull, other = 0x0009000000000002ull;
    const uint32_t mine_ina = ina(10u, 0u, 0u, 2u), their_ina = ina(10u, 0u, 0u, 1u);
    uint32_t local = 0u, opponent = 0u;

    /* The logged-on XUID names the local fighter. */
    reset_guest();
    memcpy(recomp_memory(USERS, 8u), &me, 8u);
    set_member(RECORD_A, me, mine_ina, false);
    set_member(RECORD_B, other, their_ina, false);
    set_slots(RECORD_A, RECORD_B);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == mine_ina);
    CHECK(opponent == their_ina);
    CHECK(recomp_live_player_index(local, opponent) == 1u);
    /* The same pair from the other side's seat. */
    memcpy(recomp_memory(USERS, 8u), &other, 8u);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == their_ina);
    CHECK(opponent == mine_ina);
    CHECK(recomp_live_player_index(local, opponent) == 0u);

    /* Without a logged-on user the game's own local mark decides. */
    memset(recomp_memory(USERS, 8u), 0, 8u);
    set_member(RECORD_A, me, mine_ina, true);
    set_member(RECORD_B, other, their_ina, false);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == mine_ina);
    CHECK(opponent == their_ina);

    /* Both marked, or only one fighter in the table: no session. */
    set_member(RECORD_A, me, mine_ina, true);
    set_member(RECORD_B, other, their_ina, true);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));
    set_slots(RECORD_A, 0u);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));
    set_slots(0u, 0u);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));

    /* Two fighters at one address cannot be ordered into two players: both
       sides would pick the same index and swap the pads. */
    set_slots(RECORD_A, RECORD_B);
    set_member(RECORD_A, me, mine_ina, true);
    set_member(RECORD_B, other, mine_ina, false);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));
}

static void set_slot(uint32_t slot, uint32_t record)
{
    memcpy(recomp_memory(0x00f192a8u + 4u * slot, 4u), &record, 4u);
}

static void set_slot_count(uint32_t count)
{
    memcpy(recomp_memory(PLAYER_COUNT, 4u), &count, 4u);
}

static void set_local_xuid(uint64_t xuid)
{
    memcpy(recomp_memory(LOCAL_XUID, 8u), &xuid, 8u);
}

static void set_lockstep_pair(uint64_t first, uint64_t second)
{
    memcpy(recomp_memory(LOCKSTEP_PLAYER0, 8u), &first, 8u);
    memcpy(recomp_memory(LOCKSTEP_PLAYER1, 8u), &second, 8u);
    *recomp_memory(LOCKSTEP_FLAGS, 1u) = 1u;
}

/* In a 3+ player session the game's own lockstep participants (their XUIDs in
   g_lockstep_player0_id/player1_id, valid while bit 0 of
   g_online_lockstep_flags is set) name the fighters; session slots 0 and 1
   need not be them. */
static void test_fight_pair_lockstep(void)
{
    const uint64_t spectator = 0x0009000000000001ull, other = 0x0009000000000002ull;
    const uint64_t first = 0x0009000000000003ull, local_fighter = 0x0009000000000004ull;
    const uint32_t spectator_ina = ina(10u, 0u, 0u, 1u), other_ina = ina(10u, 0u, 0u, 2u);
    const uint32_t first_ina = ina(10u, 0u, 0u, 3u), local_ina = ina(10u, 0u, 0u, 4u);
    uint32_t local = 0u, opponent = 0u;

    reset_guest();
    set_slot_count(4u);
    set_slot(0u, RECORD_A);
    set_slot(1u, RECORD_B);
    set_slot(2u, RECORD_C);
    set_slot(3u, RECORD_D);
    /* Slot 0 carries the legacy local mark, but the flag names the pair, so
       slot 0 is not a fighter and the mark is ignored. */
    set_member(RECORD_A, spectator, spectator_ina, true);
    set_member(RECORD_B, other, other_ina, false);
    set_member(RECORD_C, first, first_ina, false);
    set_member(RECORD_D, local_fighter, local_ina, false);
    set_local_xuid(local_fighter);
    set_lockstep_pair(first, local_fighter);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == local_ina);
    CHECK(opponent == first_ina);

    /* From the other fighter's seat the two swap. */
    set_local_xuid(first);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == first_ina);
    CHECK(opponent == local_ina);

    /* A spectator is neither participant: no pair, and no fallback to the
       slots, even with the legacy local mark in slot 0. */
    set_local_xuid(spectator);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));

    /* Without the lockstep pair a 3+ player session uses slots 0 and 1, as
       online_get_local_player_slot does: from the fighter marked in slot 1 it
       pairs with slot 0, and from a spectator, marked in neither slot, it
       names no pair. */
    *recomp_memory(LOCKSTEP_FLAGS, 1u) = 0u;
    set_member(RECORD_A, first, first_ina, false);
    set_member(RECORD_B, local_fighter, local_ina, true);
    set_member(RECORD_C, spectator, spectator_ina, false);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == local_ina);
    CHECK(opponent == first_ina);
    set_member(RECORD_B, local_fighter, local_ina, false);
    set_member(RECORD_C, spectator, spectator_ina, true);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));

    /* A XUID on two records at different addresses names no one. */
    set_lockstep_pair(first, local_fighter);
    set_local_xuid(local_fighter);
    set_member(RECORD_C, first, ina(10u, 0u, 0u, 9u), false);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));
    set_member(RECORD_C, spectator, spectator_ina, false);

    /* One participant is no longer in the table: no pair either, even though
       the slots alone would pair (slot 1 is marked local). */
    set_member(RECORD_B, local_fighter, local_ina, true);
    set_member(RECORD_C, spectator, spectator_ina, false);
    *recomp_memory(LOCKSTEP_FLAGS, 1u) = 0u;
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    *recomp_memory(LOCKSTEP_FLAGS, 1u) = 1u;
    set_lockstep_pair(other, 0x0009000000000009ull);
    set_local_xuid(other);
    CHECK(!recomp_game_live_fight_pair(&local, &opponent));

    /* A two-player session with a usable lockstep pair resolves it the same
       way, and without one keeps the slot fallback. */
    reset_guest();
    set_slot_count(2u);
    set_member(RECORD_A, spectator, spectator_ina, false);
    set_member(RECORD_B, other, other_ina, false);
    set_slots(RECORD_A, RECORD_B);
    set_local_xuid(other);
    set_lockstep_pair(spectator, other);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == other_ina);
    CHECK(opponent == spectator_ina);
    *recomp_memory(LOCKSTEP_FLAGS, 1u) = 0u;
    set_member(RECORD_A, spectator, spectator_ina, true);
    set_member(RECORD_B, other, other_ina, false);
    CHECK(recomp_game_live_fight_pair(&local, &opponent));
    CHECK(local == spectator_ina);
    CHECK(opponent == other_ina);
}

static void test_round_start(void)
{
    const uint64_t me = 0x0009000000000001ull, other = 0x0009000000000002ull;
    const uint32_t mine_ina = ina(10u, 0u, 0u, 2u), their_ina = ina(10u, 0u, 0u, 1u);

    reset_guest();
    live_on = true;
    memcpy(recomp_memory(USERS, 8u), &me, 8u);
    set_member(RECORD_A, me, mine_ina, true);
    set_member(RECORD_B, other, their_ina, false);
    set_slots(RECORD_A, RECORD_B);
    const RecompFunction round_start = recomp_live_fight_lookup(0x000d1000u);
    CHECK(round_start != NULL);
    if (round_start == NULL) return;

    /* The game's handshake runs first, then the leftovers are zeroed, and
       nothing beside them, and the session is asked for with the other
       fighter's address. */
    static const struct { uint32_t start, stop; } cleared[] = {
        {0x00875c20u, 0x00877c20u}, {0x00877f00u, 0x00878300u}, {0x00878310u, 0x00878390u},
        {0x00878398u, 0x0087839au},
        {0x00878bf0u, 0x008793f0u}, {0x008797f0u, 0x00879bf0u}, {0x0087a948u, 0x0087ab48u},
        {0x0087ad3cu, 0x0087ad68u},
        {0x0087ad80u, 0x0087ae00u}, {0x0087ae2cu, 0x0087ae2eu}, {0x0087bfa0u, 0x0087cfa0u},
        {0x0087d0d4u, 0x0087d0d5u}, {0x0087d25cu, 0x0087d260u},
    };
    memset(fight_ram, 0xa5, sizeof fight_ram);
    round_start_eax = 0u;
    session_active = false;
    bones_clear_at_start = false;
    round_start();
    CHECK(original_round_starts == 1u);
    CHECK(round_starts == 1u);
    CHECK(started_opponent == their_ina);
    CHECK(bones_clear_at_start);
    CHECK(fight_ram[0x0087d492u - FIGHT_BASE] == 0xffu);
    CHECK(fight_ram[0x0087d491u - FIGHT_BASE] == 0xa5u);
    CHECK(fight_ram[0x0087d493u - FIGHT_BASE] == 0xa5u);
    size_t zeroed = 0u, cleared_bytes = 0u;
    for (size_t i = 0u; i < sizeof cleared / sizeof *cleared; ++i) {
        CHECK(fight_zero(cleared[i].start, cleared[i].stop));
        CHECK(fight_ram[cleared[i].start - 1u - FIGHT_BASE] == 0xa5u);
        CHECK(fight_ram[cleared[i].stop - FIGHT_BASE] == 0xa5u);
        cleared_bytes += cleared[i].stop - cleared[i].start;
    }
    for (size_t i = 0u; i < sizeof fight_ram; ++i) zeroed += fight_ram[i] == 0u;
    CHECK(zeroed == cleared_bytes);

    /* Team Battle (g_battle_game_mode == 8) keeps g_team_battle_rosters intact. */
    memset(fight_ram, 0xa5, sizeof fight_ram);
    fight_ram[0x0087cfa0u - FIGHT_BASE] = 8u;
    round_start_eax = 0u;
    round_start();
    CHECK(original_round_starts == 2u);
    CHECK(round_starts == 2u);
    CHECK(fight_ram[0x0087d492u - FIGHT_BASE] == 0xffu);
    for (uint32_t a = 0x0087ad3cu; a < 0x0087ad68u; ++a)
        CHECK(fight_ram[a - FIGHT_BASE] == 0xa5u);

    /* An aborted handshake starts nothing and leaves the bones. */
    memset(fight_ram, 0xa5, sizeof fight_ram);
    round_start_eax = 1u;
    round_start();
    CHECK(original_round_starts == 3u);
    CHECK(round_starts == 2u);
    size_t untouched = 0u;
    for (size_t i = 0u; i < sizeof fight_ram; ++i) untouched += fight_ram[i] == 0xa5u;
    CHECK(untouched == sizeof fight_ram);
}

int main(void)
{
    test_stop_bit();
    test_player_index();
    test_hash_ranges();
    test_hash_kept_matches_ignored();
    test_window();
    test_session_ends();
    test_lookup();
    test_hidden_draw_skips();
    test_should_crouch_after_move();
    test_seed_random();
    test_seed_inputs_and_batch_reset();
    test_lockstep_frame();
    test_lockstep_shape();
    test_request_stop();
    test_stop_lockstep();
    test_fight_pair();
    test_fight_pair_lockstep();
    test_round_start();
    if (failures != 0) {
        fprintf(stderr, "live_fight_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("live_fight_test: all checks passed\n");
    return 0;
}
