/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "stage_select.h"
#include "kernel_abi.h"
#include "xbox_memory_layout.h"

#include <string.h>

/* Stage Select (issue #117). The game keeps 24-byte stage entries at 0x6e22b0:
   +0 Random flag, +1..3 the stage id per variant, +4 the name label, +8 and
   +0xc the 4:3 and wide thumbnails. 0x1354a0 lists a mode's entry numbers as
   byte rows at 0xdf5f10 and appends Random (entry 0x15); the extra row ends
   at 0xdf5f26, short of the next data the game uses (0xdf5f30). Rows are
   read only through 0x135410, 0x135510 and 0x135580, and a row's confirm runs
   through 0x1357f0. These replace all five to add Tengu's boss stage (id 18,
   the Miyama his story fights use) before Random in the regular list, and in
   the tag list online, which Live Tag and Team Battle (game mode 8) read. Other
   data follows the table, so its entry lives in the reserved kernel page.
   Labels 61, 14 and 36 are the game's unused Miyama name and thumbnails.

   Up and Down on that row step its id through the ids that share the boss stage's
   data, because retail offers only 18 of them and its own hidden X, Y and Left
   trigger picks reach the others only from 64. 27 is left out (and X with it):
   it showed a black void in game. The same pair of presses steps The Aerial
   Gardens (15, day, and 1, night) and The Great Opera (10, on fire, and 11,
   calm) through their alternate stage ids, and toggles The White Storm's storm
   flag (0x6fe9d0, the value its own X confirm sets). These three steps are
   offline only: the other grid gets a stage id only when the cursor changes row, and
   the storm flag cannot travel at all. The Koku An snowman that
   sometimes appears on The White Storm is a random stage object, not a game
   variant, so it stays random. */
enum {
    STAGE_AERIAL_DAY = 15u,
    STAGE_AERIAL_NIGHT = 1u,
    STAGE_OPERA_FIRE = 10u,
    STAGE_OPERA_CALM = 11u,
    STAGE_WHITE_STORM = 0u,
    WHITE_STORM_STORM = 0x006fe9d0u, /* u32: 0 clear, 1 snowing */
    STAGE_ENTRIES = 0x006e22b0u,
    STAGE_ENTRY_SIZE = 0x18u,
    STAGE_MODES = 0x006e22a4u, /* per list: first entry, entry count */
    STAGE_ROW_COUNT = 0x006e22aau,
    STAGE_PAD_SLOTS = 0x006e2264u, /* per pad slot: its pad index at +0 */
    STAGE_ROWS = 0x00df5f10u,
    STAGE_CURSOR = 0x00df57c4u, /* the row Left and Right move */
    STAGE_CONFIRMING = 0x00df57ceu, /* u16, set once a row is confirmed */
    STAGE_SELECTION_RANDOM = 0x00df5812u, /* u8, set when Random is confirmed */
    ONLINE_RETRY_TIMEOUT_PREVIEW = 0x001331cbu, /* return addr of 0x12f360 in 0x1330e0 */
    GAME_MODE = 0x00878392u,
    STAGE_PAD_PRESSED = 0x0087d268u, /* per pad: pressed edges, 0x30 apart */
    STAGE_TAG_MATCH = 0x0087d49du,
    FRONTEND_SELECTED_MODE = 0x00df57b4u, /* u32, 0x12 for the online scenes */
    FRONTEND_ONLINE_MODE = 0x12u,
    ONLINE_SELECT_FLAG = 0x00f252a4u,
    STAGE_PAD_STRIDE = 0x30u,
    STAGE_PAD_UP = 0x00000001u,
    STAGE_PAD_STICK_UP = 0x00010000u,
    STAGE_PAD_DOWN = 0x00000002u,
    STAGE_PAD_STICK_DOWN = 0x00020000u,
    STAGE_PAD_X = 0x00000400u, /* the game's pick of 27 from 64 */
    STAGE_CURSOR_SFX = 0x23u,
    STAGE_LOAD_SLOT_DATA = 0x001364e0u,
    STAGE_REGULAR_LIST = 2u,
    STAGE_TAG_LIST = 1u,
    STAGE_RANDOM_ENTRY = 0x15u,
    MIYAMA_ENTRY = 0x16u,
    MIYAMA_STAGE = 18u,
    AERIAL_ENTRY = 4u,
    OPERA_ENTRY = 9u,
};
#define MIYAMA_ENTRY_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc00u)
#define WHITE_STORM_VARIANT_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc40u)
#define AERIAL_ENTRY_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc50u)
#define OPERA_ENTRY_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc68u)

/* Opening the grid, confirming on a row, committing a side's stage, playing a
   sound, and the 0x1354a0 grid's stage broadcast to the session's other players. */
extern void sub_000FED70(void);
extern void sub_0012F360(void);
extern void sub_001357A0(void);
extern void sub_001357F0(void);
extern void sub_00293F00(void);
extern void sub_00298F70(void);

/* One stage group (0x693370) holds these and 27 with identical descriptors. */
static const uint8_t MIYAMA_STAGES[4] = {MIYAMA_STAGE, 64u, 63u, 65u};
/* The two ids of each retail stage with a selectable alternate. */
static const uint8_t AERIAL_STAGES[2] = {STAGE_AERIAL_DAY, STAGE_AERIAL_NIGHT};
static const uint8_t OPERA_STAGES[2] = {STAGE_OPERA_FIRE, STAGE_OPERA_CALM};

static bool miyama_stage(uint8_t id)
{
    for (unsigned i = 0u; i < 4u; ++i) if (id == MIYAMA_STAGES[i]) return true;
    return false;
}

/* steps is 1 forward or the group size minus one (one back) */
static uint8_t stage_group_step(const uint8_t *ids, unsigned count, uint8_t id, unsigned steps)
{
    for (unsigned i = 0u; i < count; ++i)
        if (id == ids[i]) return ids[(i + steps) % count];
    return ids[0];
}

static uint8_t miyama_step_stage(uint8_t id, unsigned steps)
{
    return stage_group_step(MIYAMA_STAGES, 4u, id, steps);
}

/* The ids of this retail row's alt group, or NULL for a row with no alt. */
static const uint8_t *stage_alt_ids(uint8_t id, unsigned *count)
{
    if (id == STAGE_AERIAL_DAY || id == STAGE_AERIAL_NIGHT) {
        *count = 2u;
        return AERIAL_STAGES;
    }
    if (id == STAGE_OPERA_FIRE || id == STAGE_OPERA_CALM) {
        *count = 2u;
        return OPERA_STAGES;
    }
    return NULL;
}

static uint8_t guest_byte(uint32_t address) { return *recomp_memory(address, 1u); }

/* frontend_online_select_enabled (0xcfa20). Offline modes also set game mode
   5, so the mode alone does not mark a Live match. */
static bool frontend_online_select_enabled(void)
{
    return *recomp_memory_u32(FRONTEND_SELECTED_MODE) == FRONTEND_ONLINE_MODE &&
        guest_byte(ONLINE_SELECT_FLAG) != 0u;
}

/* The storm choice is a flag, not a stage id, so it persists in the kernel page
   like Miyama's entry. */
static void white_storm_apply(void)
{
    uint8_t *variant = recomp_memory(WHITE_STORM_VARIANT_ADDRESS, 1u);
    if (*variant > 1u) *variant = 0u;
    *recomp_memory_u32(WHITE_STORM_STORM) = *variant != 0u;
}

static void white_storm_step(void)
{
    uint8_t *variant = recomp_memory(WHITE_STORM_VARIANT_ADDRESS, 1u);
    *variant = *variant == 0u ? 1u : 0u;
    white_storm_apply();
}

/* Keep the alt rows' ids in the kernel page, which rollback restores, instead
   of writing the game's stage table. Online rows start from the retail ids, not
   the variant this peer left saved offline, so both peers' rows match. */
static void stage_alt_entry_init(uint8_t entry, uint32_t address, bool keep_saved)
{
    uint8_t *dst = recomp_memory(address, STAGE_ENTRY_SIZE);
    const uint8_t saved = keep_saved ? dst[1] : 0u;
    memcpy(dst, recomp_memory(STAGE_ENTRIES + entry * STAGE_ENTRY_SIZE, STAGE_ENTRY_SIZE), STAGE_ENTRY_SIZE);
    unsigned count = 0u;
    const uint8_t *ids = stage_alt_ids(dst[1], &count);
    for (unsigned i = 0u; ids != NULL && i < count; ++i)
        if (saved == ids[i]) dst[1] = dst[2] = dst[3] = saved;
}

/* True once the copy holds this row's variant ids; a zeroed copy does not. */
static bool stage_alt_entry_seeded(uint8_t entry, uint32_t address)
{
    const uint8_t *copy = recomp_memory(address, STAGE_ENTRY_SIZE);
    if (copy[1] != copy[2] || copy[1] != copy[3]) return false;
    unsigned count = 0u;
    const uint8_t *ids = stage_alt_ids(guest_byte(STAGE_ENTRIES + entry * STAGE_ENTRY_SIZE + 1u), &count);
    for (unsigned i = 0u; ids != NULL && i < count; ++i)
        if (copy[1] == ids[i]) return true;
    return false;
}

/* Seed the copy on first use, so a lookup before the grid opens (a remembered
   stage restored at boot) reads the retail row instead of a zeroed one. */
static uint32_t stage_alt_entry(uint8_t entry)
{
    const uint32_t address = entry == AERIAL_ENTRY ? AERIAL_ENTRY_ADDRESS : OPERA_ENTRY_ADDRESS;
    if (!stage_alt_entry_seeded(entry, address)) stage_alt_entry_init(entry, address, !frontend_online_select_enabled());
    return address;
}

static uint32_t stage_entry(uint8_t entry)
{
    if (entry == MIYAMA_ENTRY) return MIYAMA_ENTRY_ADDRESS;
    if (entry == AERIAL_ENTRY || entry == OPERA_ENTRY) return stage_alt_entry(entry);
    return STAGE_ENTRIES + entry * STAGE_ENTRY_SIZE;
}

/* stage_select_build_rows forces the tag list during a tag match. */
static uint32_t stage_effective_list(uint32_t requested)
{
    return guest_byte(STAGE_TAG_MATCH) != 0u ? STAGE_TAG_LIST : requested;
}

static uint32_t stage_grid_list(void)
{
    return stage_effective_list(guest_byte(GAME_MODE) == 8u ? STAGE_TAG_LIST : STAGE_REGULAR_LIST);
}

static bool stage_list_has_miyama(uint32_t list)
{
    return list == STAGE_REGULAR_LIST || (list == STAGE_TAG_LIST && frontend_online_select_enabled());
}

static uint8_t stage_random_row(void)
{
    const uint32_t list = stage_grid_list();
    const uint8_t count = guest_byte(STAGE_MODES + list * 2u + 1u);
    return (uint8_t)(count + (stage_list_has_miyama(list) ? 1u : 0u));
}

/* The only caller of the row builder, stage_select_open_grid (0x1357a0),
   asks for the tag list in a tag match and in game mode 8, else the regular one. */
uint8_t recomp_stage_select_row_for_stage(uint8_t stage)
{
    const uint32_t list = stage_grid_list();
    const uint8_t first = guest_byte(STAGE_MODES + list * 2u);
    const uint8_t count = guest_byte(STAGE_MODES + list * 2u + 1u);
    for (uint8_t row = 0u; row < count; ++row) {
        const uint32_t entry = stage_entry((uint8_t)(first + row));
        for (uint32_t variant = 1u; variant <= 3u; ++variant)
            if (guest_byte(entry + variant) == stage) return row;
        /* An alt row's copy starts on the retail id, so a remembered other
           variant is matched through the row's group. */
        unsigned alt_count = 0u;
        const uint8_t *alt = stage_alt_ids(guest_byte(entry + 1u), &alt_count);
        for (unsigned i = 0u; alt != NULL && i < alt_count; ++i)
            if (alt[i] == stage) return row;
    }
    if (miyama_stage(stage) && stage_list_has_miyama(list))
        return count; /* build_rows puts Miyama after the regular entries */
    return 0xffu;
}

void recomp_stage_select_show_stage(uint8_t stage)
{
    if (miyama_stage(stage)) {
        uint8_t *miyama = recomp_memory(MIYAMA_ENTRY_ADDRESS, STAGE_ENTRY_SIZE);
        miyama[1] = miyama[2] = miyama[3] = stage;
        return;
    }
    /* An alt row's variant, which stage_select_build_rows keeps offline. */
    unsigned count = 0u;
    const uint8_t *ids = stage_alt_ids(stage, &count);
    if (ids != AERIAL_STAGES && ids != OPERA_STAGES) return; /* only these two rows have copies */
    const uint8_t entry = ids == AERIAL_STAGES ? AERIAL_ENTRY : OPERA_ENTRY;
    uint8_t *alt = recomp_memory(stage_alt_entry(entry), STAGE_ENTRY_SIZE);
    alt[1] = alt[2] = alt[3] = stage;
}

static RecompStageOpenHook open_hook;
static RecompStageConfirmHook confirm_hook;

void recomp_stage_select_set_open_hook(RecompStageOpenHook hook)
{
    open_hook = hook;
}

void recomp_stage_select_set_confirm_hook(RecompStageConfirmHook hook)
{
    confirm_hook = hook;
}

static uint8_t stage_row_entry(uint32_t row)
{
    const uint32_t count = guest_byte(STAGE_ROW_COUNT);
    return guest_byte(STAGE_ROWS + (row < count ? row : count - 1u));
}

static void stage_select_build_rows(void)
{
    const uint32_t list = stage_effective_list(*recomp_memory_u32(recomp_runtime.registers.esp + 4u));
    const uint8_t first = guest_byte(STAGE_MODES + list * 2u);
    const uint8_t count = guest_byte(STAGE_MODES + list * 2u + 1u);
    const bool online = frontend_online_select_enabled();
    stage_alt_entry_init(AERIAL_ENTRY, AERIAL_ENTRY_ADDRESS, !online);
    stage_alt_entry_init(OPERA_ENTRY, OPERA_ENTRY_ADDRESS, !online);
    uint8_t *rows = recomp_memory(STAGE_ROWS, count + 2u);
    uint8_t row = 0u;
    for (; row < count; ++row) rows[row] = (uint8_t)(first + row);
    if (stage_list_has_miyama(list)) {
        uint8_t *miyama = recomp_memory(MIYAMA_ENTRY_ADDRESS, STAGE_ENTRY_SIZE);
        const uint8_t selected = miyama[1];
        memcpy(miyama, recomp_memory(STAGE_ENTRIES, STAGE_ENTRY_SIZE), STAGE_ENTRY_SIZE);
        miyama[1] = miyama[2] = miyama[3] = miyama_stage(selected) ? selected : MIYAMA_STAGE;
        const uint16_t labels[3] = {61u, 14u, 36u};
        for (unsigned i = 0u; i < 3u; ++i) memcpy(miyama + 4u + i * 4u, &labels[i], 2u);
        rows[row++] = MIYAMA_ENTRY;
    }
    rows[row] = STAGE_RANDOM_ENTRY;
    *recomp_memory(STAGE_ROW_COUNT, 1u) = (uint8_t)(row + 1u);
    kernel_return(0u, row + 1u);
}

static void stage_select_row_entry(void)
{
    const uint8_t row = *recomp_memory(recomp_runtime.registers.esp + 4u, 1u);
    kernel_return(0u, stage_entry(stage_row_entry(row)));
}

static void stage_select_row_stage(void)
{
    const int8_t row = (int8_t)*recomp_memory(recomp_runtime.registers.esp + 4u, 1u);
    const uint8_t variant = *recomp_memory(recomp_runtime.registers.esp + 8u, 1u);
    kernel_return(0u, guest_byte(stage_entry(stage_row_entry(row < 0 ? 0u : (uint32_t)row)) + 1u + variant));
}

static void stage_select_find_stage(void)
{
    const uint8_t stage = *recomp_memory(recomp_runtime.registers.esp + 4u, 1u);
    const uint32_t variant_out = *recomp_memory_u32(recomp_runtime.registers.esp + 8u);
    const uint32_t count = guest_byte(STAGE_ROW_COUNT);
    for (uint32_t row = 0u; row < count; ++row) {
        const uint32_t entry = stage_entry(guest_byte(STAGE_ROWS + row));
        if (entry == MIYAMA_ENTRY_ADDRESS && miyama_stage(stage)) {
            /* A spectator's scene passes the id player 1 sent; it picks that variant again. */
            uint8_t *miyama = recomp_memory(entry, STAGE_ENTRY_SIZE);
            miyama[1] = miyama[2] = miyama[3] = stage;
            *recomp_memory(variant_out, 1u) = 1u;
            kernel_return(0u, row);
            return;
        }
        unsigned alt_count = 0u;
        const uint8_t *alt_ids = stage_alt_ids(guest_byte(entry + 1u), &alt_count);
        for (unsigned i = 0u; alt_ids != NULL && i < alt_count; ++i) {
            if (alt_ids[i] != stage) continue;
            uint8_t *alt = recomp_memory(entry, STAGE_ENTRY_SIZE);
            alt[1] = alt[2] = alt[3] = stage;
            *recomp_memory(variant_out, 1u) = 1u;
            kernel_return(0u, row);
            return;
        }
        for (uint32_t step = 1u; step <= 3u; ++step) {
            const uint8_t variant = (uint8_t)(step % 3u); /* the game tries 1, 2, then 0 */
            const uint8_t id = guest_byte(entry + 1u + variant);
            if (id < 0x80u && id == stage) { /* Random's 0xff never matches */
                *recomp_memory(variant_out, 1u) = variant;
                kernel_return(0u, row);
                return;
            }
        }
    }
    *recomp_memory(variant_out, 1u) = 0u;
    kernel_return(0u, 0u);
}

/* stage_select_open_grid (0x1357a0): every mode's Stage Select opens here with
   row 2. Default to Random (the last row) in all modes unless Remember Picks
   supplies a remembered offline stage, and clear any stale Random-confirm flag
   from an earlier match. */
static void stage_select_open_grid(void)
{
    *recomp_memory(STAGE_SELECTION_RANDOM, 1u) = 0u;
    uint32_t row = stage_random_row();
    if (open_hook != NULL) row = open_hook((uint8_t)row);
    kernel_call_lifted(sub_001357A0, &row, 1u);
    kernel_return(0u, recomp_runtime.registers.eax);
}

/* stage_preview_request (0x12f360, cdecl enable, stage, callback, slot): the
   interactive Stage Select enters (0x139660, 0x131720, 0x132fd0) and the online
   retry timeout (0x1330e0) pass stage_select_row_stage of the current row here.
   When the cursor is on Random (stage 0xff) and both stage slots are occupied,
   retail queues 0xff for stage_preview_task (0x12eb70), which rejects -1 in
   0xd56b0 and waits forever on stage_find_slot(0xff), hanging Stage Select.
   Skip 0xff loads so the preview task stays idle until a real stage or
   stage_select_pick_random runs, and mark Random confirmed on the online retry
   timeout (which unlike 0x1318e0 forgets to set 0xdf5812). */
static void stage_preview_request(void)
{
    const uint32_t from = *recomp_memory_u32(recomp_runtime.registers.esp);
    const uint32_t enable = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const uint8_t stage = *recomp_memory(recomp_runtime.registers.esp + 8u, 1u);
    if (enable != 0u && stage == 0xffu) {
        if (from == ONLINE_RETRY_TIMEOUT_PREVIEW)
            *recomp_memory(STAGE_SELECTION_RANDOM, 1u) = 1u;
        kernel_return(0u, 0u);
        return;
    }
    sub_0012F360();
}

/* 0x1357f0 (pad slot): on the Miyama row, Up steps the entry to its next
   variant and Down to its previous one, reloading the preview; that is the
   only way to reach the other three, and X does nothing. The Aerial Gardens and
   Great Opera rows step their stage id the same way, and The White Storm row
   toggles the storm flag its own X confirm uses (the Koku An snowman is a
   random object, not a game variant, so it is not a step). The three new rows
   step offline only: the pad block at 0x87d268 holds local pads, and a peer's
   grid takes a stage id only when the cursor changes row, so a stepped variant
   would never reach it. Every other row, press and frame is the game's own
   handler, whose hidden Y and Left trigger picks below 64 stay.

   A stage's id reaches the session's other players on a row change (0x1393b0
   calls 0x293f00) and on the online scene's post-confirm countdown; the
   fallback match scene the joining side runs (0x132520) applies it through
   find-stage. Up and Down change the id without moving the row, so before
   that countdown a peer keeps the variant the cursor landed on and fights a
   different season; Miyama's row, the only one that steps online, broadcasts
   the new id here. */
static void stage_select_confirm_input(void)
{
    const uint32_t pad_slot = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    const uint32_t entry = stage_entry(stage_row_entry(guest_byte(STAGE_CURSOR)));
    const uint8_t shown = guest_byte(entry + 1u);
    const bool white_storm = shown == STAGE_WHITE_STORM;
    const bool online = frontend_online_select_enabled();
    const uint8_t pad = guest_byte(STAGE_PAD_SLOTS + pad_slot * 8u);
    const uint32_t pressed = *recomp_memory_u32(STAGE_PAD_PRESSED + pad * STAGE_PAD_STRIDE);
    /* X stays the game's own storm pick; A and Start keep the Up/Down choice. */
    const bool white_storm_x = !online && white_storm && (pressed & STAGE_PAD_X) != 0u;
    /* A second player's grid still runs after the first confirms; keep the chosen id. */
    const bool confirming = (guest_byte(STAGE_CONFIRMING) | guest_byte(STAGE_CONFIRMING + 1u)) != 0u;
    const bool up = (pressed & (STAGE_PAD_UP | STAGE_PAD_STICK_UP)) != 0u;
    const bool down = (pressed & (STAGE_PAD_DOWN | STAGE_PAD_STICK_DOWN)) != 0u;
    if ((!online || entry == MIYAMA_ENTRY_ADDRESS) && !confirming && (up || down)) {
        unsigned count = 0u;
        const uint8_t *ids = stage_alt_ids(shown, &count);
        uint8_t id = shown;
        bool handled = true;
        if (entry == MIYAMA_ENTRY_ADDRESS) id = miyama_step_stage(shown, up ? 1u : 3u);
        else if (ids != NULL) id = stage_group_step(ids, count, shown, up ? 1u : count - 1u);
        else if (white_storm) white_storm_step();
        else handled = false;
        if (handled) {
            if (ids != NULL) {
                uint8_t *alt = recomp_memory(entry, STAGE_ENTRY_SIZE);
                alt[1] = alt[2] = alt[3] = id;
            } else if (entry == MIYAMA_ENTRY_ADDRESS) {
                uint8_t *miyama = recomp_memory(entry, STAGE_ENTRY_SIZE);
                miyama[1] = miyama[2] = miyama[3] = id;
            }
            const uint32_t sfx = STAGE_CURSOR_SFX;
            const uint32_t commit[4] = {1u, id, STAGE_LOAD_SLOT_DATA, 0xffffffffu};
            kernel_call_lifted(sub_000FED70, &sfx, 1u);
            kernel_call_lifted(sub_0012F360, commit, 4u);
            if (white_storm) white_storm_apply(); /* the preview commit leaves the flag alone */
            /* Only Miyama steps online. The row change path's own guard: a local side. */
            if (online && kernel_call_lifted(sub_00298F70, NULL, 0u) != 0xffffffffu) {
                const uint32_t stage = id;
                kernel_call_lifted(sub_00293F00, &stage, 1u);
            }
            kernel_return(0u, 0u);
            return;
        }
    }
    if (entry == MIYAMA_ENTRY_ADDRESS && (pressed & STAGE_PAD_X) != 0u) {
        kernel_return(0u, 0u);
        return;
    }
    const uint32_t confirmed = kernel_call_lifted(sub_001357F0, &pad_slot, 1u);
    /* The game's White Storm confirm sets the flag from A/Start or X; keep the
       row's Up/Down choice for A/Start, and make X's storm pick the choice. */
    if (white_storm && white_storm_x && confirmed != 0u)
        *recomp_memory(WHITE_STORM_VARIANT_ADDRESS, 1u) = 1u;
    if (white_storm && !online) white_storm_apply(); /* online the game's own pick stands */
    const uint8_t committed = guest_byte(stage_entry(stage_row_entry(guest_byte(STAGE_CURSOR))) + 1u);
    if (confirmed != 0u && confirm_hook != NULL && committed != 0xffu) /* Random's row is no pick */
        confirm_hook(committed);
    kernel_return(0u, confirmed);
}

/* Modes that pick stages without Stage Select read fixed lists: Time Attack
   fills one stage per opponent from the pool at 0x692ba4 (0xc7fd0, which
   swaps a pick in a stage group for a random member), and 0xc7c80 steps
   rematches through the 21 stages at 0x692bd0 or draws one of them at random
   (0xc4410, rand % EAX, from 0xc7e86 and 0xc447e). These add Miyama to each:
   to the pool, with its group narrowed to the four variants while the fill
   runs; after the 21st stage of the rotation; and as a 22nd random draw. The
   rotation and draw take the row's current variant. The state sits in the
   kernel page after the entry, so rollback restores it. */
enum {
    STAGE_GROUPS = 0x00693370u, /* per group: member list, member count */
    TIME_ATTACK_POOL = 0x00692ba4u,
    ROTATION_INDEX = 0x008783b5u,
    ROTATION_COUNT = 21u,
    RANDOM_FROM_PICK = 0x000c7e8bu, /* return addresses of the draws from 0x692bd0 */
    RANDOM_FROM_REMATCH = 0x000c4483u, /* in 0xc4460, called only from 0xc7c80 (0xc7ef1) */
};
#define MODE_PENDING_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc18u)  /* Miyama follows the 21st stage */
#define MODE_DRAWN_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc19u)    /* the draw landed on Miyama */
#define MODE_GROUP_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc1cu)    /* the four variants */
#define MODE_POOL_ADDRESS (XBOX_KERNEL_DATA_BASE + 0xc20u)     /* the pool and Miyama */
#define MODE_POOL_SIZE 0x20u

extern void sub_000C4410(void);
extern void sub_000C7C80(void);
extern void sub_000C7FD0(void);

static uint8_t miyama_current(void)
{
    const uint8_t id = guest_byte(MIYAMA_ENTRY_ADDRESS + 1u);
    return miyama_stage(id) ? id : MIYAMA_STAGE;
}

static void stage_fill_random_stages(void)
{
    uint32_t args[2] = {*recomp_memory_u32(recomp_runtime.registers.esp + 4u),
        *recomp_memory_u32(recomp_runtime.registers.esp + 8u)};
    if (args[0] != TIME_ATTACK_POOL) {
        kernel_return(0u, kernel_call_lifted(sub_000C7FD0, args, 2u));
        return;
    }
    uint8_t *pool = recomp_memory(MODE_POOL_ADDRESS, MODE_POOL_SIZE);
    uint32_t count = 0u;
    while (count < MODE_POOL_SIZE - 2u && guest_byte(TIME_ATTACK_POOL + count) != 0xffu) {
        pool[count] = guest_byte(TIME_ATTACK_POOL + count);
        ++count;
    }
    pool[count] = MIYAMA_STAGE;
    pool[count + 1u] = 0xffu;
    memcpy(recomp_memory(MODE_GROUP_ADDRESS, 4u), MIYAMA_STAGES, 4u);
    uint8_t *group = recomp_memory(STAGE_GROUPS, 5u); /* Miyama's group comes first */
    uint8_t saved[5];
    memcpy(saved, group, 5u);
    const uint32_t list = MODE_GROUP_ADDRESS;
    memcpy(group, &list, 4u);
    group[4] = 4u;
    args[0] = MODE_POOL_ADDRESS;
    const uint32_t result = kernel_call_lifted(sub_000C7FD0, args, 2u);
    memcpy(group, saved, 5u);
    kernel_return(0u, result);
}

static void stage_random_below(void)
{
    const uint32_t from = *recomp_memory_u32(recomp_runtime.registers.esp);
    if (recomp_runtime.registers.eax != ROTATION_COUNT || (from != RANDOM_FROM_PICK && from != RANDOM_FROM_REMATCH)) {
        kernel_return(0u, kernel_call_lifted(sub_000C4410, NULL, 0u));
        return;
    }
    recomp_runtime.registers.eax = ROTATION_COUNT + 1u;
    uint32_t drawn = kernel_call_lifted(sub_000C4410, NULL, 0u);
    if (drawn == ROTATION_COUNT) { /* the caller reads 0x692bd0[0]; the pick replaces it */
        *recomp_memory(MODE_DRAWN_ADDRESS, 1u) = 1u;
        drawn = 0u;
    }
    kernel_return(0u, drawn);
}

static void stage_pick_next(void)
{
    uint8_t *pending = recomp_memory(MODE_PENDING_ADDRESS, 1u);
    uint8_t *drawn = recomp_memory(MODE_DRAWN_ADDRESS, 1u);
    uint8_t *index = recomp_memory(ROTATION_INDEX, 1u);
    const uint8_t before = *index;
    if (before != 0u) *pending = 0u; /* Miyama only follows the wrap to 0 */
    *drawn = 0u;
    uint32_t stage = kernel_call_lifted(sub_000C7C80, NULL, 0u) & 0xffu;
    if (*drawn != 0u) {
        *drawn = 0u;
        stage = miyama_current();
    } else if (*index != before) { /* the rotation stepped */
        if (*pending != 0u) {
            *pending = 0u;
            *index = before;
            stage = miyama_current();
        } else if (before == ROTATION_COUNT - 1u) {
            *pending = 1u;
        }
    }
    kernel_return(0u, stage);
}

RecompFunction recomp_stage_select_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case 0x0012f360u: return stage_preview_request;
    case 0x00135410u: return stage_select_row_entry;
    case 0x001354a0u: return stage_select_build_rows;
    case 0x00135510u: return stage_select_row_stage;
    case 0x00135580u: return stage_select_find_stage;
    case 0x001357a0u: return stage_select_open_grid;
    case 0x001357f0u: return stage_select_confirm_input;
    case 0x000c4410u: return stage_random_below;
    case 0x000c7c80u: return stage_pick_next;
    case 0x000c7fd0u: return stage_fill_random_stages;
    default: return NULL;
    }
}
