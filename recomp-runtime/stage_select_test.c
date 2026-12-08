/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "stage_select.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint8_t guest_stack[0x200];                 /* at 0xf00, the arguments at 0x1000 */
static uint8_t variant_out;                        /* at 0x3000 */
static uint8_t pad_slots[0x20];                    /* at 0x6e2264, 8 bytes per slot */
static uint8_t stage_table[0x6e2500u - 0x6e22a0u]; /* list modes, row count and entries */
static uint8_t pad_pressed[0x60];                  /* at 0x87d268, two pads */
static uint8_t stage_tag_match;                    /* at 0x87d49d */
static uint8_t game_mode;                          /* at 0x878392 */
static uint8_t stage_cursor;                       /* at 0xdf57c4 */
static uint8_t stage_confirming[2];               /* at 0xdf57ce */
static uint8_t stage_selection_random;             /* at 0xdf5812 */
static uint8_t stage_rows[32];                     /* at 0xdf5f10 */
static uint8_t kernel_page[0x80];                  /* reserved page +0xc00 */
static uint32_t white_storm_storm;                 /* at 0x6fe9d0 */
static uint8_t stage_groups[8];                    /* at 0x693370 */
static uint8_t time_attack_pool[0x16];             /* at 0x692ba4 */
static uint8_t rotation_index;                     /* at 0x8783b5 */
static uint32_t selected_mode;                     /* at 0xdf57b4 */
static uint8_t online_select_flag;                 /* at 0xf252a4 */

/* The ids one stage group (0x693370) holds; Up steps through them in order. */
static const uint8_t MIYAMA_IDS[4] = {18u, 64u, 63u, 65u};

/* The 21 stage entries at 0x6e22b0, with made-up ids except where the alternates
   are: entry 4 is The Aerial Gardens (15), 8 The White Storm (0), 9 The Great
   Opera (10) and 10 the stage after it (12), as in the retail table. */
static void build_stage_entries(uint8_t *entries)
{
    for (unsigned i = 0u; i < 0x15u; ++i) memset(entries + i * 0x18u + 1u, (int)(i + 30u), 3u);
    memset(entries + 4u * 0x18u + 1u, 15, 3u);
    memset(entries + 8u * 0x18u + 1u, 0, 3u);
    memset(entries + 9u * 0x18u + 1u, 10, 3u);
    memset(entries + 10u * 0x18u + 1u, 12, 3u);
    entries[0x15u * 0x18u] = 1u;
    memset(entries + 0x15u * 0x18u + 1u, 0xff, 3u);
}

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= 0x0f00u && address + width <= 0x1100u) return &guest_stack[address - 0x0f00u];
    if (address >= 0x6e2264u && address + width <= 0x6e2264u + sizeof pad_slots) return &pad_slots[address - 0x6e2264u];
    if (address >= 0x6e22a0u && address + width <= 0x6e22a0u + sizeof stage_table)
        return &stage_table[address - 0x6e22a0u];
    if (address >= 0x87d268u && address + width <= 0x87d268u + sizeof pad_pressed) return &pad_pressed[address - 0x87d268u];
    if (address == 0x87d49du && width == 1u) return &stage_tag_match;
    if (address == 0x878392u && width == 1u) return &game_mode;
    if (address == 0xdf57c4u && width == 1u) return &stage_cursor;
    if (address >= 0xdf57ceu && address + width <= 0xdf57ceu + sizeof stage_confirming)
        return &stage_confirming[address - 0xdf57ceu];
    if (address == 0xdf5812u && width == 1u) return &stage_selection_random;
    if (address >= 0xdf5f10u && address + width <= 0xdf5f10u + sizeof stage_rows) return &stage_rows[address - 0xdf5f10u];
    if (address >= XBOX_KERNEL_DATA_BASE + 0xc00u && address + width <= XBOX_KERNEL_DATA_BASE + 0xc00u + sizeof kernel_page)
        return &kernel_page[address - XBOX_KERNEL_DATA_BASE - 0xc00u];
    if (address == 0x3000u && width == 1u) return &variant_out;
    if (address >= 0x693370u && address + width <= 0x693370u + sizeof stage_groups) return &stage_groups[address - 0x693370u];
    if (address >= 0x692ba4u && address + width <= 0x692ba4u + sizeof time_attack_pool)
        return &time_attack_pool[address - 0x692ba4u];
    if (address == 0x8783b5u && width == 1u) return &rotation_index;
    if (address == 0x6fe9d0u && width == 4u) return (uint8_t *)&white_storm_storm;
    if (address == 0xdf57b4u && width == 4u) return (uint8_t *)&selected_mode;
    if (address == 0xf252a4u && width == 1u) return &online_select_flag;
    abort();
}
uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

static uint32_t call_cdecl(uint32_t address, uint32_t a, uint32_t b)
{
    RecompFunction function = recomp_stage_select_lookup_manual(address);
    if (function == NULL) return 0xdeadu;
    recomp_runtime.registers.esp = 0x1000u;
    *recomp_memory_u32(0x1004u) = a;
    *recomp_memory_u32(0x1008u) = b;
    function();
    return recomp_runtime.registers.esp == 0x1004u ? recomp_runtime.registers.eax : 0xbeefu;
}

/* The lifted functions the confirm and open hooks call, as the game would run them. */
static uint32_t sfx_played, commit_calls, commit_side, commit_id, commit_loader, commit_slot;
static uint32_t opened_row, open_calls, original_calls, original_slot;
static uint32_t online_slot, sent_stage, sent_count; /* 0x298f70 and 0x293f00 */

static uint32_t arg(unsigned i) { return *recomp_memory_u32(recomp_runtime.registers.esp + 4u * i); }
static void ret(uint32_t eax)
{
    recomp_runtime.registers.eax = eax;
    recomp_runtime.registers.esp += 4u;
}

void sub_000FED70(void)
{
    sfx_played = arg(1u);
    ret(0u);
}
void sub_0012F360(void)
{
    ++commit_calls;
    commit_side = arg(1u);
    commit_id = arg(2u);
    commit_loader = arg(3u);
    commit_slot = arg(4u);
    ret(commit_side == 0u ? 2u : 1u);
}
void sub_001357A0(void)
{
    ++open_calls;
    opened_row = arg(1u);
    ret(0u);
}
void sub_001357F0(void)
{
    ++original_calls;
    original_slot = arg(1u);
    if (stage_cursor == 8u) { /* The White Storm row: A/Start clears, X storms. */
        const uint8_t pad = pad_slots[arg(1u) * 8u];
        const uint32_t pressed = *recomp_memory_u32(0x87d268u + pad * 0x30u);
        *recomp_memory_u32(0x6fe9d0u) = (pressed & 0x400u) != 0u ? 1u : 0u;
        ret(1u);
        return;
    }
    ret(0x77u);
}
/* online_get_local_player_slot and the grid's stage broadcast. */
void sub_00298F70(void) { ret(online_slot); }
void sub_00293F00(void)
{
    sent_stage = arg(1u) & 0xffu;
    ++sent_count;
    ret(0u);
}

/* Stage select lists the regular stages, then Tengu's boss stage, then Random;
   the tag list is unchanged. Row lookups go both ways through the new entry,
   and Up on it steps through the five ids of its stage group. */
static int test_stage_select(void)
{
    const char *failed = NULL;
    uint8_t *modes = &stage_table[4], *entries = &stage_table[0x10];
    modes[2] = 0x10u; modes[3] = 5u; modes[4] = 0u; modes[5] = 0x15u; /* tag: 16-20, regular: 0-20 */
    build_stage_entries(entries);
    if (call_cdecl(0x001354a0u, 2u, 0u) != 23u || stage_table[0xa] != 23u ||
        stage_rows[20] != 20u || stage_rows[21] != 0x16u || stage_rows[22] != 0x15u) failed = "regular rows";
    else if (call_cdecl(0x00135510u, 21u, 0u) != 18u || call_cdecl(0x00135510u, 3u, 1u) != 33u ||
        call_cdecl(0x00135510u, 40u, 0u) != 0xffu) failed = "row stage"; /* past the end clamps to Random */
    else if (recomp_stage_select_row_for_stage(30u) != 0u || recomp_stage_select_row_for_stage(50u) != 20u ||
        recomp_stage_select_row_for_stage(18u) != 21u || recomp_stage_select_row_for_stage(0xffu) != 0xffu)
        failed = "row for stage";
    else if (call_cdecl(0x00135410u, 21u, 0u) != XBOX_KERNEL_DATA_BASE + 0xc00u ||
        kernel_page[4] != 61u || kernel_page[5] != 0u || kernel_page[8] != 14u || kernel_page[9] != 0u ||
        kernel_page[12] != 36u || kernel_page[13] != 0u) failed = "Miyama entry";
    else if (call_cdecl(0x00135410u, 22u, 0u) != 0x6e22b0u + 0x15u * 0x18u) failed = "Random entry";
    else if (call_cdecl(0x00135410u, 9u, 0u) != XBOX_KERNEL_DATA_BASE + 0xc68u ||
        call_cdecl(0x00135410u, 10u, 0u) != 0x6e22b0u + 10u * 0x18u) failed = "Opera entry";
    if (failed != NULL) {
        fprintf(stderr, "FAIL stage select: %s\n", failed);
        return 0;
    }
    variant_out = 9;
    if (call_cdecl(0x00135580u, 18u, 0x3000u) != 21u || variant_out != 1) failed = "find Miyama";
    else if (call_cdecl(0x00135580u, 0xffu, 0x3000u) != 0u || variant_out != 0) failed = "find missing";
    else if (call_cdecl(0x001354a0u, 1u, 0u) != 6u || stage_rows[4] != 20u || stage_rows[5] != 0x15u)
        failed = "short list";
    stage_tag_match = 1u;
    if (failed == NULL && call_cdecl(0x001354a0u, 2u, 0u) != 6u) failed = "tag list";
    else if (failed == NULL && (recomp_stage_select_row_for_stage(46u) != 0u ||
        recomp_stage_select_row_for_stage(50u) != 4u || recomp_stage_select_row_for_stage(18u) != 0xffu))
        failed = "tag row for stage";
    selected_mode = 0x12u; /* the online scenes, without a session */
    if (failed == NULL && call_cdecl(0x001354a0u, 2u, 0u) != 6u) failed = "tag list without a session";
    online_select_flag = 1u; /* Live Tag, and Team Battle passes list 1 untagged */
    if (failed == NULL && (call_cdecl(0x001354a0u, 1u, 0u) != 7u || stage_rows[4] != 20u ||
        stage_rows[5] != 0x16u || stage_rows[6] != 0x15u || call_cdecl(0x00135510u, 5u, 0u) != 18u))
        failed = "online tag list";
    else if (failed == NULL && recomp_stage_select_row_for_stage(18u) != 5u) failed = "online tag Miyama row";
    /* Team Battle opens the grid with list 1 and no tag flag (game mode 8): the
       lookup must read the rows the builder makes for that list, with and
       without Miyama. */
    stage_tag_match = 0u;
    game_mode = 8u;
    online_select_flag = 0u;
    selected_mode = 0u;
    if (failed == NULL && (call_cdecl(0x001354a0u, 1u, 0u) != 6u ||
        recomp_stage_select_row_for_stage(50u) != 4u || recomp_stage_select_row_for_stage(18u) != 0xffu ||
        stage_rows[recomp_stage_select_row_for_stage(46u)] != 16u ||
        stage_rows[recomp_stage_select_row_for_stage(50u)] != 20u)) failed = "mode 8 list";
    online_select_flag = 1u;
    selected_mode = 0x12u;
    if (failed == NULL && (call_cdecl(0x001354a0u, 1u, 0u) != 7u ||
        recomp_stage_select_row_for_stage(18u) != 5u || stage_rows[5] != 0x16u)) failed = "online mode 8 list";
    game_mode = 5u;
    stage_tag_match = 0u;
    modes[0] = 0u; modes[1] = 3u; /* list 0 stays unchanged online */
    if (failed == NULL && (call_cdecl(0x001354a0u, 0u, 0u) != 4u || stage_rows[3] != 0x15u))
        failed = "online list 0";
    selected_mode = 0u;
    online_select_flag = 0u;
    stage_tag_match = 0u;
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

/* Up on the Miyama row is the only way to reach the other three variants: it
   steps 18 to 64, 63 and 65, then back to 18, sounds the row and commits the
   preview each time, and in an online select with a local side broadcasts the
   new id as a row change does; Down steps back the same way. X (27, a black
   void) does nothing there. Other rows and other presses stay the game's. */
static int test_miyama_variants(void)
{
    const char *failed = NULL;
    /* A remembered variant set before the grid opens is the one its row shows. */
    recomp_stage_select_show_stage(64u);
    call_cdecl(0x001354a0u, 2u, 0u);
    if (kernel_page[1] != 64u || kernel_page[2] != 64u || kernel_page[3] != 64u) failed = "remembered variant";
    recomp_stage_select_show_stage(3u); /* not Miyama: the row keeps its variant */
    if (failed == NULL && kernel_page[1] != 64u) failed = "other stage leaves Miyama";
    /* A remembered Aerial Gardens night or Great Opera calm, before its row's
       copy holds it, still finds the row, and the grid opens on it. */
    if (failed == NULL && (recomp_stage_select_row_for_stage(1u) != 4u ||
        recomp_stage_select_row_for_stage(11u) != 9u)) failed = "alt variant row";
    recomp_stage_select_show_stage(1u);
    call_cdecl(0x001354a0u, 2u, 0u);
    if (failed == NULL && (kernel_page[0x51] != 1u || kernel_page[1] != 64u)) failed = "remembered alt variant";
    recomp_stage_select_show_stage(11u);
    call_cdecl(0x001354a0u, 2u, 0u);
    if (failed == NULL && kernel_page[0x69] != 11u) failed = "remembered opera variant";
    recomp_stage_select_show_stage(10u);
    recomp_stage_select_show_stage(15u); /* back to day for the steps below */
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 18u;
    call_cdecl(0x001354a0u, 2u, 0u);
    stage_cursor = 21u; /* the Miyama row */
    pad_slots[3u * 8u] = 1u; /* slot 3 reads pad 1 */
    *recomp_memory_u32(0x87d268u) = 0x400u; /* pad 0 is not the one read */
    *recomp_memory_u32(0x87d298u) = 0x1u; /* pad 1's D-pad Up */
    for (unsigned i = 1u; i <= 4u; ++i) {
        const uint8_t id = MIYAMA_IDS[i % 4u];
        sfx_played = 0u;
        if (i == 4u) *recomp_memory_u32(0x87d298u) = 0x10000u; /* left-stick up */
        if (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u || kernel_page[1] != id || kernel_page[2] != id ||
            kernel_page[3] != id || sfx_played != 0x23u || commit_side != 1u || commit_id != id ||
            commit_loader != 0x1364e0u || commit_slot != 0xffffffffu) {
            failed = "Miyama up";
            break;
        }
    }
    for (unsigned i = 1u; i <= 4u && failed == NULL; ++i) {
        const uint8_t id = MIYAMA_IDS[(4u - i) % 4u]; /* 65, 63, 64, 18 */
        *recomp_memory_u32(0x87d298u) = i == 4u ? 0x20000u : 0x2u; /* D-pad Down, then left-stick down */
        if (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u || kernel_page[1] != id || commit_id != id) failed = "Miyama down";
    }
    stage_cursor = 3u;
    original_calls = 0u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0x77u || original_calls != 1u ||
        original_slot != 3u)) failed = "other row";
    stage_cursor = 21u;
    *recomp_memory_u32(0x87d298u) = 0x400u; /* X, the game's pick of 27 */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u || original_calls != 1u))
        failed = "X";
    *recomp_memory_u32(0x87d298u) = 0x800u; /* Y, which belongs to the game's handler */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0x77u || original_calls != 2u))
        failed = "other press";
    *recomp_memory_u32(0x87d298u) = 0x1u;
    stage_confirming[1] = 1u; /* after a confirm, Up leaves the chosen id alone */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0x77u || original_calls != 3u ||
        kernel_page[1] != 18u)) failed = "confirmed";
    stage_confirming[1] = 0u;
    variant_out = 9u;
    if (failed == NULL && (call_cdecl(0x00135580u, 27u, 0x3000u) != 0u || variant_out != 0u ||
        kernel_page[1] != 18u)) failed = "find 27";
    for (unsigned i = 1u; i < 4u && failed == NULL; ++i) { /* find-stage restores the online scene's id */
        kernel_page[1] = kernel_page[2] = kernel_page[3] = 18u;
        variant_out = 9u;
        if (call_cdecl(0x00135580u, MIYAMA_IDS[i], 0x3000u) != 21u || variant_out != 1u ||
            kernel_page[1] != MIYAMA_IDS[i] || kernel_page[2] != MIYAMA_IDS[i] ||
            kernel_page[3] != MIYAMA_IDS[i]) failed = "find variant";
    }
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 63u; /* a rebuilt list keeps the pick */
    if (failed == NULL && (call_cdecl(0x001354a0u, 2u, 0u) != 23u ||
        kernel_page[1] != 63u || kernel_page[2] != 63u || kernel_page[3] != 63u)) failed = "kept variant";
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 7u;
    if (failed == NULL && (call_cdecl(0x001354a0u, 2u, 0u) != 23u ||
        kernel_page[1] != 18u || kernel_page[2] != 18u || kernel_page[3] != 18u)) failed = "reset variant";
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 65u; /* Random reads the current variant */
    if (failed == NULL && call_cdecl(0x00135510u, 21u, 0u) != 65u) failed = "Random variant";
    /* Up and Down broadcast the new id like a row change does, so a peer's
       fallback match scene follows; offline, or with no local side, they send
       nothing. */
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 18u;
    stage_cursor = 21u;
    *recomp_memory_u32(0x87d298u) = 0x1u;
    selected_mode = 0x12u;
    online_select_flag = 1u;
    online_slot = 1u;
    sent_count = 0u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[1] != 64u || sent_count != 1u || sent_stage != 64u)) failed = "online send";
    online_slot = 0xffffffffu;
    sent_count = 0u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[1] != 63u || sent_count != 0u)) failed = "online no side";
    online_slot = 1u;
    selected_mode = 0u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[1] != 65u || sent_count != 0u)) failed = "offline no send";
    online_select_flag = 0u;
    online_slot = 0u;
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

/* Up/Down on The Aerial Gardens and The Great Opera rows steps their stage id
   to the alternate and back. The White Storm row toggles the storm flag its own
   confirm uses, and the confirm keeps the chosen flag instead of the button's.
   Find-stage, which the online match scene uses, restores the peer's alt id. */
static int test_stage_alts(void)
{
    const char *failed = NULL;
    uint8_t *entries = &stage_table[0x10];
    uint8_t *aerial = recomp_memory(XBOX_KERNEL_DATA_BASE + 0xc50u, 0x18u);
    uint8_t *opera = recomp_memory(XBOX_KERNEL_DATA_BASE + 0xc68u, 0x18u);
    build_stage_entries(entries);
    memset(aerial + 1u, 15, 3u);
    memset(opera + 1u, 10, 3u);
    kernel_page[0x40] = 0u; /* White Storm variant: clear */
    white_storm_storm = 9u;
    call_cdecl(0x001354a0u, 2u, 0u);
    pad_slots[3u * 8u] = 1u;
    *recomp_memory_u32(0x87d268u) = 0x400u;
    *recomp_memory_u32(0x87d298u) = 0x1u; /* D-pad Up */
    stage_cursor = 4u; /* The Aerial Gardens */
    if (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u || aerial[1] != 1u ||
        aerial[2] != 1u || aerial[3] != 1u ||
        commit_id != 1u || sfx_played != 0x23u) failed = "Aerial up";
    call_cdecl(0x001354a0u, 2u, 0u); /* a rebuilt list keeps the alt */
    if (failed == NULL && aerial[1] != 1u) failed = "kept Aerial alt";
    *recomp_memory_u32(0x87d298u) = 0x2u; /* D-pad Down */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        aerial[1] != 15u || commit_id != 15u)) failed = "Aerial down";
    stage_cursor = 9u; /* The Great Opera */
    *recomp_memory_u32(0x87d298u) = 0x1u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        opera[1] != 11u || opera[2] != 11u ||
        opera[3] != 11u || commit_id != 11u)) failed = "Opera up";
    if (failed == NULL && (entries[9u * 0x18u + 1u] != 10u ||
        entries[9u * 0x18u + 2u] != 10u || entries[9u * 0x18u + 3u] != 10u ||
        entries[4u * 0x18u + 1u] != 15u || entries[4u * 0x18u + 2u] != 15u ||
        entries[4u * 0x18u + 3u] != 15u)) failed = "retail ids kept";
    call_cdecl(0x001354a0u, 2u, 0u); /* a rebuilt list keeps the alt */
    if (failed == NULL && opera[1] != 11u) failed = "kept Opera alt";
    *recomp_memory_u32(0x87d298u) = 0x2u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        opera[1] != 10u || commit_id != 10u)) failed = "Opera down";
    stage_cursor = 8u; /* The White Storm */
    *recomp_memory_u32(0x87d298u) = 0x1u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        entries[8u * 0x18u + 1u] != 0u || kernel_page[0x40] != 1u ||
        white_storm_storm != 1u || commit_id != 0u)) failed = "Storm flag up";
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[0x40] != 0u || white_storm_storm != 0u)) failed = "Storm flag down";
    *recomp_memory_u32(0x87d298u) = 0x2u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[0x40] != 1u || white_storm_storm != 1u)) failed = "Storm flag toggle";
    *recomp_memory_u32(0x87d298u) = 0x100u; /* A: the game's confirm would clear the flag */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 1u ||
        kernel_page[0x40] != 1u || white_storm_storm != 1u)) failed = "Storm confirm";
    *recomp_memory_u32(0x87d298u) = 0x2u; /* back to clear */
    call_cdecl(0x001357f0u, 3u, 0xdeadu);
    *recomp_memory_u32(0x87d298u) = 0x400u; /* X remains the game's storm pick */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 1u ||
        kernel_page[0x40] != 1u || white_storm_storm != 1u)) failed = "Storm X";
    *recomp_memory_u32(0x87d298u) = 0u; /* the next frame must keep X's pick */
    call_cdecl(0x001357f0u, 3u, 0xdeadu);
    if (failed == NULL && (kernel_page[0x40] != 1u || white_storm_storm != 1u))
        failed = "Storm X next frame";
    memset(aerial + 1u, 15, 3u);
    memset(opera + 1u, 10, 3u);
    variant_out = 9u;
    if (failed == NULL && (call_cdecl(0x00135580u, 1u, 0x3000u) != 4u || variant_out != 1u ||
        aerial[1] != 1u || aerial[2] != 1u || aerial[3] != 1u)) failed = "find Aerial night";
    variant_out = 9u;
    if (failed == NULL && (call_cdecl(0x00135580u, 11u, 0x3000u) != 9u || variant_out != 1u ||
        opera[1] != 11u || opera[2] != 11u || opera[3] != 11u)) failed = "find Opera calm";
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

/* A lookup before the grid opens (a remembered stage restored at boot) must
   see the retail rows, not the alt rows' kernel-page copies while they are
   still zero: id 0 would match The Aerial Gardens' row before The White
   Storm's, and the retail alt ids would match nothing. */
static int test_stage_entry_early(void)
{
    const char *failed = NULL;
    build_stage_entries(&stage_table[0x10]);
    memset(&kernel_page[0x40], 0, 0x40); /* nothing has filled the copies yet */
    stage_table[0xa] = 23u;
    for (unsigned row = 0u; row < 21u; ++row) stage_rows[row] = (uint8_t)row;
    stage_rows[21] = 0x16u;
    stage_rows[22] = 0x15u;
    const uint32_t aerial = call_cdecl(0x00135410u, 4u, 0u);
    const uint32_t opera = call_cdecl(0x00135410u, 9u, 0u);
    if (aerial != XBOX_KERNEL_DATA_BASE + 0xc50u || opera != XBOX_KERNEL_DATA_BASE + 0xc68u)
        failed = "early entry addresses";
    else if (*recomp_memory(aerial + 1u, 1u) != 15u || *recomp_memory(aerial + 2u, 1u) != 15u ||
        *recomp_memory(aerial + 3u, 1u) != 15u || *recomp_memory(opera + 1u, 1u) != 10u)
        failed = "early retail ids";
    variant_out = 9u;
    if (failed == NULL && (call_cdecl(0x00135580u, 0u, 0x3000u) != 8u || variant_out != 1u))
        failed = "early find White Storm";
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

/* Up and Down are offline only: the other grid takes a stage id only when the
   cursor changes row, so a stepped variant would desync and the storm flag
   cannot travel at all. Every variant press passes to the game's handler and
   leaves the entry and the flag as they were. */
static int test_stage_alts_offline_only(void)
{
    const char *failed = NULL;
    uint8_t *modes = &stage_table[4], *entries = &stage_table[0x10];
    uint8_t *aerial = recomp_memory(XBOX_KERNEL_DATA_BASE + 0xc50u, 0x18u);
    uint8_t *opera = recomp_memory(XBOX_KERNEL_DATA_BASE + 0xc68u, 0x18u);
    build_stage_entries(entries);
    modes[2] = 0x10u; modes[3] = 5u; modes[4] = 0u; modes[5] = 0x15u; /* tag: 16-20, regular: 0-20 */
    call_cdecl(0x001354a0u, 2u, 0u);
    pad_slots[3u * 8u] = 1u;
    *recomp_memory_u32(0x87d268u) = 0x400u; /* pad 0 is not the one read */
    *recomp_memory_u32(0x87d298u) = 0x1u; /* D-pad Up */
    memset(aerial + 1u, 15, 3u);
    memset(opera + 1u, 10, 3u);
    selected_mode = 0x12u;
    online_select_flag = 1u;
    memset(aerial + 1u, 1, 3u); /* a variant saved offline is not carried into an online grid */
    memset(opera + 1u, 11, 3u);
    call_cdecl(0x001354a0u, 2u, 0u);
    if (aerial[1] != 15u || aerial[2] != 15u || aerial[3] != 15u || opera[1] != 10u ||
        opera[2] != 10u || opera[3] != 10u) failed = "online rows retail";
    memset(aerial + 1u, 15, 3u);
    memset(opera + 1u, 10, 3u);
    original_calls = 0u;
    commit_id = 0x99u;
    stage_cursor = 4u; /* The Aerial Gardens */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0x77u || original_calls != 1u ||
        aerial[1] != 15u || aerial[2] != 15u || aerial[3] != 15u ||
        commit_id != 0x99u)) failed = "online Aerial";
    stage_cursor = 9u; /* The Great Opera */
    *recomp_memory_u32(0x87d298u) = 0x2u; /* D-pad Down */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0x77u ||
        opera[1] != 10u || opera[2] != 10u || opera[3] != 10u)) failed = "online Opera";
    stage_cursor = 8u; /* The White Storm */
    kernel_page[0x40] = 0u;
    white_storm_storm = 0u;
    *recomp_memory_u32(0x87d298u) = 0x1u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 1u ||
        kernel_page[0x40] != 0u || white_storm_storm != 0u)) failed = "online storm";
    kernel_page[0x40] = 1u; /* a storm saved offline does not override the game's online pick */
    white_storm_storm = 1u;
    *recomp_memory_u32(0x87d298u) = 0x2u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 1u ||
        kernel_page[0x40] != 1u || white_storm_storm != 0u)) failed = "online storm down";
    kernel_page[0x40] = 0u;
    *recomp_memory_u32(0x87d298u) = 0x400u; /* X stays the game's storm pick online */
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 1u ||
        kernel_page[0x40] != 0u || white_storm_storm != 1u)) failed = "online storm X";
    stage_cursor = 21u; /* Miyama's row still steps online, as before */
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 18u;
    *recomp_memory_u32(0x87d298u) = 0x1u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        kernel_page[1] == 18u)) failed = "online Miyama";
    selected_mode = 0u;
    online_select_flag = 0u;
    stage_cursor = 4u;
    if (failed == NULL && (call_cdecl(0x001357f0u, 3u, 0xdeadu) != 0u ||
        aerial[1] != 1u)) failed = "offline Aerial";
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

/* The lifted stage pickers, as the game runs them: the fill copies the pool
   and the group it sees, the draw returns a set value, and the next-stage
   pick either steps the 21-stage rotation or draws from it through 0xc4410. */
static uint32_t fill_list, fill_count, fill_group_list, drawn_value, pick_draws;
static uint8_t fill_pool[0x20], fill_group_count;
static const uint8_t ROTATION[21] = {0, 8, 9, 10, 12, 15, 19, 21, 24, 31, 41, 48, 49, 50, 51, 52, 53, 57, 54, 55, 56};

void sub_000C7FD0(void)
{
    fill_list = arg(1u);
    fill_count = arg(2u);
    if (fill_list == XBOX_KERNEL_DATA_BASE + 0xc20u) memcpy(fill_pool, recomp_memory(fill_list, sizeof fill_pool), sizeof fill_pool);
    memcpy(&fill_group_list, stage_groups, 4u);
    fill_group_count = stage_groups[4];
    ret(0u);
}
void sub_000C4410(void)
{
    ret(drawn_value);
}
void sub_000C7C80(void)
{
    uint8_t stage;
    if (pick_draws) {
        recomp_runtime.registers.esp -= 4u;
        *recomp_memory_u32(recomp_runtime.registers.esp) = 0x000c7e8bu;
        recomp_runtime.registers.eax = 21u;
        recomp_stage_select_lookup_manual(0x000c4410u)();
        stage = ROTATION[recomp_runtime.registers.eax];
    } else {
        stage = ROTATION[rotation_index];
        if (++rotation_index >= 21u) rotation_index = 0u;
    }
    ret(0xabcd00u | stage);
}

/* Time Attack's pool gains Miyama, with its group narrowed to the four
   variants only while the fill runs; other pools pass through. The rotation
   runs Miyama after its 21st stage, and the draw's 22nd result is Miyama, both
   on the row's current variant. Draws from other callers are left alone. */
static int test_mode_rotations(void)
{
    const char *failed = NULL;
    static const uint8_t pool[] = {48, 53, 0, 12, 52, 50, 15, 57, 19, 31, 41, 21, 8, 49, 10, 9, 56, 51, 55, 54, 0xff};
    memcpy(time_attack_pool, pool, sizeof pool);
    const uint32_t group_list = 0x693300u;
    memcpy(stage_groups, &group_list, 4u);
    stage_groups[4] = 5u;
    kernel_page[1] = kernel_page[2] = kernel_page[3] = 63u;
    call_cdecl(0x000c7fd0u, 0x692ba4u, 8u);
    uint32_t restored;
    memcpy(&restored, stage_groups, 4u);
    if (fill_list != XBOX_KERNEL_DATA_BASE + 0xc20u || fill_count != 8u || memcmp(fill_pool, pool, 20u) != 0 ||
        fill_pool[20] != 18u || fill_pool[21] != 0xffu) failed = "time attack pool";
    else if (fill_group_list != XBOX_KERNEL_DATA_BASE + 0xc1cu || fill_group_count != 4u ||
        memcmp(&kernel_page[0x1c], MIYAMA_IDS, 4u) != 0) failed = "narrowed group";
    else if (restored != group_list || stage_groups[4] != 5u) failed = "restored group";
    else if (call_cdecl(0x000c7fd0u, 0x692b00u, 3u) != 0u || fill_list != 0x692b00u || fill_count != 3u)
        failed = "other pool";
    rotation_index = 19u;
    static const uint8_t expected[4] = {55u, 56u, 63u, 0u};
    for (unsigned i = 0u; i < 4u && failed == NULL; ++i)
        if (call_cdecl(0x000c7c80u, 0u, 0u) != expected[i]) failed = "rotation";
    if (failed == NULL && (rotation_index != 1u || kernel_page[0x18] != 0u)) failed = "rotation index";
    kernel_page[0x18] = 1u; /* a pending step the index has since left behind */
    rotation_index = 5u;
    if (failed == NULL && (call_cdecl(0x000c7c80u, 0u, 0u) != 15u || rotation_index != 6u || kernel_page[0x18] != 0u))
        failed = "stale pending";
    pick_draws = 1u;
    drawn_value = 21u;
    if (failed == NULL && (call_cdecl(0x000c7c80u, 0u, 0u) != 63u || kernel_page[0x19] != 0u)) failed = "Miyama draw";
    drawn_value = 4u;
    if (failed == NULL && call_cdecl(0x000c7c80u, 0u, 0u) != 12u) failed = "stage draw";
    pick_draws = 0u;
    *recomp_memory_u32(0x1000u) = 0x00123456u; /* a draw from elsewhere */
    recomp_runtime.registers.esp = 0x1000u;
    recomp_runtime.registers.eax = 21u;
    drawn_value = 21u;
    recomp_stage_select_lookup_manual(0x000c4410u)();
    if (failed == NULL && (recomp_runtime.registers.eax != 21u || kernel_page[0x19] != 0u)) failed = "other draw";
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

static uint8_t open_hook_seen_default, open_hook_return;
static uint8_t test_open_hook(uint8_t default_row)
{
    open_hook_seen_default = default_row;
    return open_hook_return;
}

static uint32_t call_preview(uint32_t from, uint32_t enable, uint32_t stage)
{
    RecompFunction function = recomp_stage_select_lookup_manual(0x0012f360u);
    if (function == NULL) return 0xdeadu;
    recomp_runtime.registers.esp = 0x1000u;
    *recomp_memory_u32(0x1000u) = from;
    *recomp_memory_u32(0x1004u) = enable;
    *recomp_memory_u32(0x1008u) = stage;
    *recomp_memory_u32(0x100cu) = 0x001364e0u;
    *recomp_memory_u32(0x1010u) = 0xffffffffu;
    function();
    return recomp_runtime.registers.esp == 0x1004u ? recomp_runtime.registers.eax : 0xbeefu;
}

/* Stage Select opens on Random in every mode (regular, offline Tag/Team,
   online Regular/Tag/Team) unless an open hook overrides it, and clears any
   stale Random-confirm flag. Preview requests for Random (0xff) are skipped so
   stage_preview_task never deadlocks, and only the online retry timeout marks
   Random confirmed, even while the other side is confirming. */
static int test_default_random(void)
{
    const char *failed = NULL;
    uint8_t *modes = &stage_table[4];
    modes[2] = 0x10u; modes[3] = 5u; modes[4] = 0u; modes[5] = 0x15u; /* tag: 16-20, regular: 0-20 */
    build_stage_entries(&stage_table[0x10]);
    const struct { uint8_t tag, mode, online; uint32_t want; const char *name; } cases[] = {
        {0u, 5u, 0u, 22u, "offline regular"},
        {1u, 5u, 0u, 5u, "offline tag"},
        {0u, 8u, 0u, 5u, "offline mode 8"},
        {0u, 5u, 1u, 22u, "online regular"},
        {1u, 5u, 1u, 6u, "online tag"},
        {0u, 8u, 1u, 6u, "online mode 8"},
    };
    recomp_stage_select_set_open_hook(NULL);
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        stage_tag_match = cases[i].tag;
        game_mode = cases[i].mode;
        selected_mode = cases[i].online ? 0x12u : 0u;
        online_select_flag = cases[i].online;
        stage_selection_random = 1u;
        open_calls = 0u;
        opened_row = 99u;
        if (call_cdecl(0x001357a0u, 2u, 0u) != 0u || open_calls != 1u ||
            opened_row != cases[i].want || stage_selection_random != 0u) {
            failed = cases[i].name;
            break;
        }
    }
    stage_tag_match = 0u;
    game_mode = 5u;
    selected_mode = 0u;
    online_select_flag = 0u;
    open_hook_seen_default = 0u;
    open_hook_return = 4u;
    recomp_stage_select_set_open_hook(test_open_hook);
    if (failed == NULL && (call_cdecl(0x001357a0u, 2u, 0u) != 0u ||
        open_hook_seen_default != 22u || opened_row != 4u)) failed = "open hook override";
    recomp_stage_select_set_open_hook(NULL);

    commit_calls = 0u;
    stage_confirming[0] = stage_confirming[1] = 0u;
    stage_selection_random = 0u;
    if (failed == NULL && (call_preview(0x00139790u, 1u, 0xffu) != 0u ||
        commit_calls != 0u || stage_selection_random != 0u)) failed = "enter random preview skipped";
    stage_confirming[0] = 1u;
    if (failed == NULL && (call_preview(0x00139790u, 1u, 0xffu) != 0u ||
        commit_calls != 0u || stage_selection_random != 0u)) failed = "enter random while other side confirms";
    if (failed == NULL && (call_preview(0x001331cbu, 1u, 0xffu) != 0u ||
        commit_calls != 0u || stage_selection_random != 1u)) failed = "online retry timeout random";
    stage_confirming[0] = 0u;
    stage_selection_random = 0u;
    if (failed == NULL && (call_preview(0x00139790u, 0u, 0xffu) != 2u ||
        commit_calls != 1u || commit_side != 0u)) failed = "disable preview passes through";
    if (failed == NULL && (call_preview(0x00139790u, 1u, 15u) != 1u ||
        commit_calls != 2u || commit_id != 15u || stage_selection_random != 0u)) failed = "real stage preview passes through";
    if (failed != NULL) fprintf(stderr, "FAIL stage select: %s\n", failed);
    return failed == NULL;
}

int main(void)
{
    if (recomp_stage_select_lookup_manual(0x00135400u) != NULL) return 1;
    return test_stage_entry_early() && test_stage_select() && test_miyama_variants() &&
        test_stage_alts() && test_stage_alts_offline_only() && test_mode_rotations() &&
        test_default_random() ? 0 : 1;
}
