/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "menu_categories.h"
#include "kernel_abi.h"
#include "menu_quit.h"
#include "quit_icon.h"
#include "runner_assets.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Condenses groups of main-menu modes into XMB-style categories in the order:
   STORY > VERSUS > BATTLE > DOA ONLINE > SETTINGS > BONUS > QUIT GAME
   - BATTLE:   Time Attack (1), Survival (2), Tag Battle (3), Team Battle (4), Sparring (6)
   - SETTINGS: Settings (0x0a), PC Settings, User Profile (0x16)
   - BONUS:    Watch (8), Replay (9), Ranking (0x18), Collection (0xb),
               CG Gallery (0x17), Jukebox (offline), Booster (0x15)

   Each category replaces its unlocked members in g_frontend_carousel_order
   (0xdf5d18) with a single horizontal slot at its first member's position.
   When focused, a vertical column above the horizontal bar (y 104..286) shows
   up to 4 items at once with the active sub-mode affixed at y 168; Up and Down
   cycle through the category's members through the game's pad-repeat helpers
   (0x11b3f0 / 0x11b450), play the carousel move tick (0x23) and refresh the
   bottom help bar; A launches the active member. */

extern void sub_001285F0(void);
extern void sub_00075A50(void);
extern void sub_0011B3F0(void);
extern void sub_0011B450(void);
extern void sub_000FE450(void);
extern void sub_001345C0(void);
extern void sub_0006A3E0(void);
extern void sub_000A0920(void);
extern void sub_002BB87E(void);

enum {
    CAROUSEL_DRAW_THUNK = 0x0012b610u,
    MENU_TABLE = 0x006e20a0u,           /* 16 entries x 28 bytes */
    MENU_COUNT = 0x006e2260u,           /* u8 */
    MENU_LIST = 0x00df5d18u,            /* u8[16] unlocked table indices */
    MENU_CONTEXT = 0x00df5698u,         /* +0x120: cursor */
    PLAYER_SELECT_STATES = 0x00df56b0u, /* 4 x 0x40; +0x20 == 0 when no dialog active */
    SELECTED_MODE = 0x00df57b4u,        /* u32 */
    HELP_BLINK_RESET = 0x00df57e0u,     /* u32, set to 0xffffffff on help update */
    CAROUSEL = 0x00df5d28u,             /* +0x08 state, +0x2c step, +0x2e total, +0x30 visible, +0x34 stride */
    PAD_SLOTS = 0x006e2264u,            /* 4 x 8 bytes; +2 connected */
    FRAME_STEP_FLOAT = 0x008a56e8u,     /* f32, 1.0 at 60 Hz */

    UI_SPRITE_ALIGN = 0x0088ee94u,      /* u8: (h_align & 3) | ((v_align & 3) << 2) */
    UI_SPRITE_ALPHA = 0x008a098cu,      /* f32 */
    UI_SPRITE_SCALE_X = 0x008a0990u,    /* f32 */
    UI_SPRITE_SCALE_Y = 0x008a0994u,    /* f32 */

    OPTIONS_MODE = 0x0au,
    SOUND_MOVE = 0x23u,
    LABEL_LOG_W = 7, LABEL_LOG_H = 5, PICTURE_LOG = 7,
    WORD_H = 24,
    MAX_CATEGORY_MEMBERS = 8,
};

typedef void (*IconDraw)(float, uint8_t *, uint8_t *);

typedef enum LabelKind {
    LABEL_NATIVE = 0,      /* reuses a game sprite ID directly */
    LABEL_SECOND_WORD,     /* slices second word of label_source_sprite */
    LABEL_BONUS,           /* builds BONUS via recomp_menu_make_bonus_label */
} LabelKind;

typedef enum MemberKind {
    MEMBER_GAME = 0,
    MEMBER_PC_SETTINGS,
    MEMBER_JUKEBOX,
} MemberKind;

typedef struct MemberSpec {
    MemberKind kind;
    uint32_t mode; /* game mode ID for MEMBER_GAME */
} MemberSpec;

typedef struct CategorySpec {
    const char *name;
    LabelKind label_kind;
    unsigned label_slot, picture_slot, wide_slot; /* used when draw_icon != NULL */
    uint32_t label_source_sprite;                 /* LABEL_NATIVE: sprite ID; LABEL_SECOND_WORD: source sprite */
    uint32_t native_picture, native_wide;         /* used when draw_icon == NULL */
    IconDraw draw_icon;
    uint8_t member_count;
    MemberSpec members[MAX_CATEGORY_MEMBERS];
} CategorySpec;

enum { CAT_BATTLE = 0, CAT_SETTINGS = 1, CAT_BONUS = 2 };

static const CategorySpec CATEGORY_SPECS[] = {
    {
        "battle",
        LABEL_SECOND_WORD,
        RECOMP_RUNNER_SPRITE_BATTLE_LABEL,
        RECOMP_RUNNER_SPRITE_BATTLE_PICTURE,
        RECOMP_RUNNER_SPRITE_BATTLE_WIDE,
        0x0007000fu, /* TEAM BATTLE -> BATTLE */
        0u, 0u,
        recomp_battle_icon_draw,
        5u,
        {
            {MEMBER_GAME, 1u}, /* Time Attack */
            {MEMBER_GAME, 2u}, /* Survival */
            {MEMBER_GAME, 3u}, /* Tag Battle */
            {MEMBER_GAME, 4u}, /* Team Battle */
            {MEMBER_GAME, 6u}, /* Sparring */
        },
    },
    {
        "settings",
        LABEL_NATIVE,
        0u,
        RECOMP_RUNNER_SPRITE_SETTINGS_PICTURE,
        RECOMP_RUNNER_SPRITE_SETTINGS_WIDE,
        0x00070009u, /* SETTINGS */
        0u, 0u,
        recomp_settings_icon_draw,
        3u,
        {
            {MEMBER_GAME, 0x0au}, /* Settings */
            {MEMBER_PC_SETTINGS, 0x0au},
            {MEMBER_GAME, 0x16u}, /* User Profile */
        },
    },
    {
        "bonus",
        LABEL_BONUS,
        RECOMP_RUNNER_SPRITE_BONUS_LABEL,
        RECOMP_RUNNER_SPRITE_BONUS_PICTURE,
        RECOMP_RUNNER_SPRITE_BONUS_WIDE,
        0x00070010u, /* palette source for reload refresh */
        0u, 0u,
        recomp_extras_icon_draw,
        7u,
        {
            {MEMBER_GAME, 8u},     /* Watch */
            {MEMBER_GAME, 9u},     /* Replay / Battle Viewer */
            {MEMBER_GAME, 0x18u},  /* Ranking */
            {MEMBER_GAME, 0x0bu},  /* Collection */
            {MEMBER_GAME, 0x17u},  /* CG Gallery */
            {MEMBER_JUKEBOX, 0x0au},
            {MEMBER_GAME, 0x15u},  /* Booster */
        },
    },
};

enum { CATEGORY_COUNT = (int)(sizeof CATEGORY_SPECS / sizeof CATEGORY_SPECS[0]) };

typedef struct TopSlotSpec {
    bool is_category;
    uint32_t id; /* game mode ID or CAT_* index */
} TopSlotSpec;

static const TopSlotSpec TOP_ORDER[] = {
    {false, 0x00u},        /* STORY */
    {false, 0x05u},        /* VERSUS */
    {true,  CAT_BATTLE},   /* BATTLE */
    {false, 0x12u},        /* DOA ONLINE */
    {true,  CAT_SETTINGS}, /* SETTINGS */
    {true,  CAT_BONUS},    /* BONUS */
};

typedef struct CategoryMember {
    MemberKind kind;
    uint8_t table_idx;     /* fallback game table index written to MENU_LIST */
    uint32_t entry_addr;   /* 28-byte carousel entry (game table or runner entry) */
    uint32_t mode;
    uint32_t help_override;/* 0 = game's 0x1345c0(mode), else runner text ID */
} CategoryMember;

typedef struct CategoryState {
    uint32_t entry;      /* 28-byte guest carousel entry */
    int position;        /* horizontal carousel index, or -1 if absent */
    CategoryMember members[MAX_CATEGORY_MEMBERS];
    uint8_t count;       /* active members present */
    uint8_t selected;    /* active sub-mode index (0..count-1) */
    bool label_made;
    float open_alpha;    /* smooth 0..1 visibility of vertical column */
    float scroll_pos;    /* continuous scroll position around selected */
    float scroll_target; /* continuous target so circular wrap glides the short way */
    bool scroll_valid;
} CategoryState;

static bool installed;
static bool owns_pc, owns_jukebox;
static uint32_t scratch_pair; /* 8-byte guest scratch for sub_00075A50 */
static CategoryState categories[CATEGORY_COUNT];

static uint32_t u32(uint32_t address) { return *recomp_memory_u32(address); }
static void set_u32(uint32_t address, uint32_t v) { *recomp_memory_u32(address) = v; }

static float read_f32(uint32_t address)
{
    float v;
    memcpy(&v, recomp_memory(address, sizeof v), sizeof v);
    return v;
}

static void write_f32(uint32_t address, float v)
{
    memcpy(recomp_memory(address, sizeof v), &v, sizeof v);
}

static int16_t read_s16(uint32_t address)
{
    int16_t v;
    memcpy(&v, recomp_memory(address, sizeof v), sizeof v);
    return v;
}

static uint32_t pack_xy_layer(int x, int y, uint8_t layer)
{
    return ((uint32_t)x & 0xfffu) | (((uint32_t)y & 0xfffu) << 12) | ((uint32_t)layer << 24);
}

static CategoryState *category_at(int position, int *out_index)
{
    if (!installed || position < 0) return NULL;
    for (int i = 0; i < CATEGORY_COUNT; ++i) {
        if (categories[i].position == position && categories[i].count > 0u) {
            if (out_index != NULL) *out_index = i;
            return &categories[i];
        }
    }
    return NULL;
}

/* ---- Install ---------------------------------------------------------- */

void recomp_menu_categories_install(uint32_t picture_palette)
{
    memset(categories, 0, sizeof categories);
    owns_pc = owns_jukebox = false;
    scratch_pair = recomp_runner_alloc(8u, 4u);
    if (picture_palette == 0u) {
        uint32_t colours;
        picture_palette = recomp_runner_palette(&colours);
        for (unsigned i = 0u; i < 256u; ++i) {
            uint32_t a, g;
            if (i >= 64u) { a = 255u; g = (i - 64u) * 255u / 191u; }
            else { a = (i / 8u) * 255u / 7u; g = (i % 8u) * 255u / 7u; }
            set_u32(colours + 4u * i, a << 24 | g << 16 | g << 8 | g);
        }
    }
    for (int i = 0; i < CATEGORY_COUNT; ++i) {
        const CategorySpec *spec = &CATEGORY_SPECS[i];
        CategoryState *cat = &categories[i];
        cat->position = -1;
        cat->entry = recomp_runner_alloc(28u, 4u);
        const uint32_t label_id = spec->label_kind == LABEL_NATIVE
            ? spec->label_source_sprite : recomp_runner_sprite_id(spec->label_slot);
        const uint32_t pic_id = spec->draw_icon != NULL
            ? recomp_runner_sprite_id(spec->picture_slot) : spec->native_picture;
        const uint32_t wide_id = spec->draw_icon != NULL
            ? recomp_runner_sprite_id(spec->wide_slot) : spec->native_wide;
        const uint32_t ids[4] = {spec->members[0].mode, label_id, pic_id, wide_id};
        for (unsigned j = 0u; j < 4u; ++j) set_u32(cat->entry + 4u * j, ids[j]);
        if (spec->label_kind != LABEL_NATIVE) {
            recomp_runner_sprite(spec->label_slot, LABEL_LOG_W, LABEL_LOG_H, picture_palette);
            recomp_runner_sprite_size(spec->label_slot, 1, WORD_H);
        } else {
            cat->label_made = true;
        }
        if (spec->draw_icon != NULL) {
            const unsigned pictures[2] = {spec->picture_slot, spec->wide_slot};
            for (unsigned j = 0u; j < 2u; ++j) {
                recomp_runner_sprite(pictures[j], PICTURE_LOG, PICTURE_LOG, picture_palette);
                recomp_runner_sprite_size(pictures[j], QUIT_ICON_SIZE, QUIT_ICON_SIZE);
                recomp_menu_write_picture(pictures[j], j == 0u ? 1.0f : 0.75f, spec->draw_icon);
            }
        }
    }
    installed = true;
}

/* ---- Carousel condensing & queries ------------------------------------ */

static int mode_category(uint32_t mode)
{
    for (int c = 0; c < CATEGORY_COUNT; ++c) {
        const CategorySpec *spec = &CATEGORY_SPECS[c];
        for (uint8_t m = 0u; m < spec->member_count; ++m)
            if (spec->members[m].kind == MEMBER_GAME && spec->members[m].mode == mode) return c;
    }
    return -1;
}

void recomp_menu_categories_on_build(void)
{
    if (!installed) return;
    owns_pc = owns_jukebox = false;
    bool had_selected[CATEGORY_COUNT];
    uint8_t prev_kind[CATEGORY_COUNT];
    uint32_t prev_mode[CATEGORY_COUNT];
    for (int c = 0; c < CATEGORY_COUNT; ++c) {
        CategoryState *cat = &categories[c];
        had_selected[c] = cat->count > 0u && cat->selected < cat->count;
        if (had_selected[c]) {
            prev_kind[c] = cat->members[cat->selected].kind;
            prev_mode[c] = cat->members[cat->selected].mode;
        } else {
            prev_kind[c] = 0u;
            prev_mode[c] = 0u;
        }
        cat->position = -1;
        cat->count = 0u;
    }
    const uint8_t count = *recomp_memory(MENU_COUNT, 1u);
    if (count == 0u || count > 16u) return;
    uint8_t original[16];
    memcpy(original, recomp_memory(MENU_LIST, count), count);

    const uint32_t pc_entry = recomp_menu_quit_pc_entry();
    const uint32_t jukebox_entry = recomp_menu_quit_jukebox_entry();

    /* Collect each category's active members in the spec's display order. */
    for (int c = 0; c < CATEGORY_COUNT; ++c) {
        const CategorySpec *spec = &CATEGORY_SPECS[c];
        CategoryState *cat = &categories[c];
        uint8_t fallback_table_idx = 0u;
        for (uint8_t m = 0u; m < spec->member_count; ++m) {
            const MemberSpec *ms = &spec->members[m];
            if (ms->kind == MEMBER_GAME) {
                for (uint8_t i = 0u; i < count; ++i) {
                    const uint8_t idx = original[i];
                    if (idx < 16u && u32(MENU_TABLE + (uint32_t)idx * 28u) == ms->mode) {
                        if (cat->count == 0u) fallback_table_idx = idx;
                        cat->members[cat->count++] = (CategoryMember){
                            MEMBER_GAME, idx, MENU_TABLE + (uint32_t)idx * 28u, ms->mode, 0u};
                        break;
                    }
                }
            } else if (ms->kind == MEMBER_PC_SETTINGS && pc_entry != 0u) {
                cat->members[cat->count++] = (CategoryMember){
                    MEMBER_PC_SETTINGS, fallback_table_idx, pc_entry, OPTIONS_MODE, RECOMP_RUNNER_TEXT_PC_MENU};
                owns_pc = true;
            } else if (ms->kind == MEMBER_JUKEBOX && jukebox_entry != 0u) {
                cat->members[cat->count++] = (CategoryMember){
                    MEMBER_JUKEBOX, fallback_table_idx, jukebox_entry, OPTIONS_MODE, RECOMP_RUNNER_TEXT_JUKEBOX};
                owns_jukebox = true;
            }
        }
        uint8_t restored = 0u;
        if (had_selected[c]) {
            for (uint8_t i = 0u; i < cat->count; ++i) {
                if (cat->members[i].kind == prev_kind[c] && cat->members[i].mode == prev_mode[c]) {
                    restored = i;
                    break;
                }
            }
        }
        cat->selected = restored;
        cat->scroll_pos = cat->scroll_target = (float)cat->selected;
        cat->scroll_valid = true;
    }

    /* Rebuild the horizontal list in TOP_ORDER:
       STORY > VERSUS > BATTLE > DOA ONLINE > SETTINGS > BONUS (+ any unlisted unlocked modes). */
    uint8_t compacted[16];
    uint8_t new_count = 0u;
    bool placed[16];
    memset(placed, 0, sizeof placed);

    for (size_t s = 0u; s < sizeof TOP_ORDER / sizeof TOP_ORDER[0]; ++s) {
        if (TOP_ORDER[s].is_category) {
            CategoryState *cat = &categories[TOP_ORDER[s].id];
            if (cat->count == 0u || new_count >= 16u) continue;
            cat->position = new_count;
            const CategoryMember *active = &cat->members[cat->selected];
            compacted[new_count++] = active->table_idx;
            set_u32(cat->entry, active->mode);
        } else {
            for (uint8_t i = 0u; i < count; ++i) {
                const uint8_t idx = original[i];
                if (!placed[i] && idx < 16u && u32(MENU_TABLE + (uint32_t)idx * 28u) == TOP_ORDER[s].id) {
                    placed[i] = true;
                    if (new_count < 16u) compacted[new_count++] = idx;
                    break;
                }
            }
        }
    }
    for (uint8_t i = 0u; i < count; ++i) {
        if (placed[i]) continue;
        const uint8_t idx = original[i];
        const int c = idx < 16u ? mode_category(u32(MENU_TABLE + (uint32_t)idx * 28u)) : -1;
        if (c >= 0 && categories[c].count > 0u) continue;
        if (new_count < 16u) compacted[new_count++] = idx;
    }

    memcpy(recomp_memory(MENU_LIST, new_count), compacted, new_count);
    *recomp_memory(MENU_COUNT, 1u) = new_count;
}

static void ensure_category_label(const CategorySpec *spec, CategoryState *cat)
{
    if (spec->label_kind == LABEL_NATIVE) return;
    RecompGameSprite word;
    if (!cat->label_made) {
        if (spec->label_kind == LABEL_SECOND_WORD) {
            cat->label_made = recomp_menu_make_second_word_label(spec->label_source_sprite, spec->label_slot, spec->name);
        } else if (spec->label_kind == LABEL_BONUS) {
            cat->label_made = recomp_menu_make_bonus_label(spec->label_slot);
        }
    } else if (recomp_game_sprite(spec->label_source_sprite, WORD_H, &word)) {
        recomp_runner_sprite_palette(spec->label_slot, word.palette);
    }
}

uint32_t recomp_menu_categories_entry(int position)
{
    int idx = -1;
    CategoryState *cat = category_at(position, &idx);
    if (cat == NULL) return 0u;
    ensure_category_label(&CATEGORY_SPECS[idx], cat);
    set_u32(cat->entry, cat->members[cat->selected].mode);
    return cat->entry;
}

bool recomp_menu_categories_mode(int position, uint32_t *out_mode)
{
    CategoryState *cat = category_at(position, NULL);
    if (cat == NULL) return false;
    *out_mode = cat->members[cat->selected].mode;
    return true;
}

bool recomp_menu_categories_help(int position, uint32_t *out_help)
{
    CategoryState *cat = category_at(position, NULL);
    if (cat == NULL) return false;
    const uint32_t override = cat->members[cat->selected].help_override;
    if (override == 0u) return false;
    *out_help = override;
    return true;
}

bool recomp_menu_categories_owns_pc_settings(void) { return installed && owns_pc; }
bool recomp_menu_categories_owns_jukebox(void) { return installed && owns_jukebox; }

bool recomp_menu_categories_is_pc_selected(int position)
{
    CategoryState *cat = category_at(position, NULL);
    return cat != NULL && cat->members[cat->selected].kind == MEMBER_PC_SETTINGS;
}

bool recomp_menu_categories_is_jukebox_selected(int position)
{
    CategoryState *cat = category_at(position, NULL);
    return cat != NULL && cat->members[cat->selected].kind == MEMBER_JUKEBOX;
}

/* ---- Vertical XMB input ----------------------------------------------- */

static void refresh_help_bar(uint32_t mode)
{
    set_u32(HELP_BLINK_RESET, 0xffffffffu);
    RecompFunction help_fn = recomp_menu_quit_lookup_manual(0x001345c0u);
    if (help_fn == NULL) help_fn = sub_001345C0;
    const uint32_t help_id = kernel_call_lifted(help_fn, &mode, 1u);

    RecompFunction text_fn = recomp_runner_assets_lookup_manual(0x0006a3e0u);
    if (text_fn == NULL) text_fn = sub_0006A3E0;
    const uint32_t text_args[2] = {help_id, 0xffu};
    const uint32_t text_ptr = kernel_call_lifted(text_fn, text_args, 2u);

    const uint32_t show_args[6] = {0u, 1u, text_ptr, 0u, 0u, 0u};
    kernel_call_lifted(sub_000A0920, show_args, 6u);
}

void recomp_menu_categories_on_update(uint32_t scene_context, uint8_t prev_cursor, bool confirmed)
{
    if (!installed || confirmed) return;
    if (scene_context == 0u || u32(scene_context + 0x20u) != 1u) return;
    const uint32_t carousel_state = u32(CAROUSEL + 0x08u);
    if (carousel_state == 6u || carousel_state == 7u) return;

    const uint8_t cur_cursor = *recomp_memory(MENU_CONTEXT + 0x120u, 1u);
    if (cur_cursor != prev_cursor) return; /* moved horizontally this frame */

    CategoryState *cat = category_at((int)cur_cursor, NULL);
    if (cat == NULL || cat->count <= 1u) return;

    float dt = read_f32(FRAME_STEP_FLOAT);
    if (!(dt > 0.0f)) dt = 1.0f;
    uint32_t repeat = (uint32_t)lrintf(15.0f / dt);
    if (repeat < 1u) repeat = 1u;

    int delta = 0;
    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        if (*recomp_memory(PAD_SLOTS + slot * 8u + 2u, 1u) == 0u) continue;
        if (u32(PLAYER_SELECT_STATES + slot * 0x40u + 0x20u) != 0u) continue;
        const uint32_t args[3] = {PAD_SLOTS + slot * 8u, repeat, repeat};
        const bool up = kernel_call_lifted(sub_0011B3F0, args, 3u) != 0u;
        const bool down = kernel_call_lifted(sub_0011B450, args, 3u) != 0u;
        if (up != down) {
            delta = up ? -1 : 1;
            break;
        }
    }
    if (delta == 0) return;

    cat->selected = (uint8_t)((cat->selected + cat->count + delta) % cat->count);
    if (!cat->scroll_valid) {
        cat->scroll_pos = cat->scroll_target = (float)cat->selected;
        cat->scroll_valid = true;
    } else if (cat->count >= 5u) {
        cat->scroll_target += (float)delta;
    } else {
        cat->scroll_target = (float)cat->selected;
    }
    const CategoryMember *active = &cat->members[cat->selected];
    *recomp_memory(MENU_LIST + (uint32_t)cat->position, 1u) = active->table_idx;
    set_u32(cat->entry, active->mode);
    set_u32(SELECTED_MODE, active->mode);

    const uint32_t sfx_args[2] = {SOUND_MOVE, 0u};
    kernel_call_lifted(sub_000FE450, sfx_args, 2u);
    refresh_help_bar(active->mode);
}

/* ---- Vertical XMB drawing --------------------------------------------- */

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static void draw_sprite(uint32_t sprite_id, int x, int y, uint8_t layer,
    uint8_t align, float scale, float alpha)
{
    if (sprite_id == 0u || alpha <= 0.005f || scale <= 0.005f) return;
    write_f32(UI_SPRITE_ALPHA, clamp01(alpha));
    write_f32(UI_SPRITE_SCALE_X, scale);
    write_f32(UI_SPRITE_SCALE_Y, scale);
    *recomp_memory(UI_SPRITE_ALIGN, 1u) = align;
    set_u32(scratch_pair, sprite_id);
    set_u32(scratch_pair + 4u, pack_xy_layer(x, y, layer));
    kernel_call_lifted(sub_00075A50, &scratch_pair, 1u);
}

static void draw_category_column(CategoryState *cat, int center_x, bool widescreen, float menu_fade)
{
    /* The clear vertical space between the top MODE SELECT banner (~y 96) and
       the horizontal carousel's centre icon (y 292) holds up to 4 displayed
       items (rel -1, 0, +1, +2): the active sub-mode stays affixed at y 168
       while neighbours cycle through it and fade out before reaching either
       boundary. Categories with 5+ members wrap circularly through the
       invisible back of the wheel; shorter categories (2-4 members) glide
       linearly without mid-scroll wrapping. */
    const float ANCHOR_Y = 168.0f;
    const float STEP_Y = 46.0f;
    const float ICON_SCALE_DIM = 0.31f;
    const float ICON_SCALE_SEL = 0.46f;
    const float LABEL_SCALE_DIM = 0.76f;
    const float LABEL_SCALE_SEL = 0.96f;
    const float ALPHA_DIM = 0.48f;
    const float ALPHA_FAR = 0.38f;
    const float TOP_FADE = -1.42f;
    const float BOT_FADE = 2.42f;
    const float WINDOW_CENTER = 0.5f;
    const int LABEL_OFFSET_X = 36;
    const int LABEL_OFFSET_Y = 2;

    const unsigned n = cat->count;
    if (n <= 1u) return;

    if (!cat->scroll_valid) {
        cat->scroll_pos = cat->scroll_target = (float)cat->selected;
        cat->scroll_valid = true;
    } else {
        const float diff = cat->scroll_target - cat->scroll_pos;
        if (fabsf(diff) < 0.002f) {
            cat->scroll_pos = cat->scroll_target = (float)cat->selected;
        } else {
            cat->scroll_pos += diff * 0.28f;
        }
    }

    const float slide_y = (1.0f - cat->open_alpha) * 10.0f;
    const float column_alpha = cat->open_alpha * menu_fade;
    if (column_alpha <= 0.005f) return;

    const bool circular = n >= 5u;
    const float half_n = 0.5f * (float)n;
    for (unsigned i = 0u; i < n; ++i) {
        float rel = (float)i - cat->scroll_pos;
        if (circular) {
            while (rel > WINDOW_CENTER + half_n) rel -= (float)n;
            while (rel <= WINDOW_CENTER - half_n) rel += (float)n;
        }
        if (rel <= TOP_FADE || rel >= BOT_FADE) continue;

        const float dist = fabsf(rel);
        const float focus = clamp01(1.0f - dist);
        float item_alpha;
        if (rel < -1.0f) {
            item_alpha = ALPHA_DIM * (rel - TOP_FADE) / (-1.0f - TOP_FADE);
        } else if (rel <= 1.0f) {
            item_alpha = ALPHA_DIM + (1.0f - ALPHA_DIM) * focus;
        } else if (rel <= 2.0f) {
            item_alpha = ALPHA_DIM + (ALPHA_FAR - ALPHA_DIM) * (rel - 1.0f);
        } else {
            item_alpha = ALPHA_FAR * (BOT_FADE - rel) / (BOT_FADE - 2.0f);
        }
        const float alpha = item_alpha * column_alpha;
        if (alpha <= 0.005f) continue;

        const CategoryMember *m = &cat->members[i];
        if (m->kind == MEMBER_PC_SETTINGS) recomp_menu_quit_ensure_pc_label();
        else if (m->kind == MEMBER_JUKEBOX) recomp_menu_quit_ensure_jukebox_label();

        const float icon_scale = ICON_SCALE_DIM + (ICON_SCALE_SEL - ICON_SCALE_DIM) * focus;
        const float label_scale = LABEL_SCALE_DIM + (LABEL_SCALE_SEL - LABEL_SCALE_DIM) * focus;
        const uint32_t label_sprite = u32(m->entry_addr + 4u);
        const uint32_t icon_sprite = u32(m->entry_addr + (widescreen ? 12u : 8u));
        const int y = (int)lrintf(ANCHOR_Y + rel * STEP_Y + slide_y);
        const bool sel = dist < 0.5f;
        /* Icon centred on the carousel's focus column (align 0x05: H+V centre);
           label left-aligned beside it (align 0x04: H-left, V-centre). */
        draw_sprite(icon_sprite, center_x, y, sel ? 3u : 4u, 0x05u, icon_scale, alpha);
        draw_sprite(label_sprite, center_x + LABEL_OFFSET_X, y + LABEL_OFFSET_Y, 2u, 0x04u,
            label_scale, alpha);
    }

    /* Leave UI draw state clean as sub_001285F0 does. */
    write_f32(UI_SPRITE_ALPHA, 1.0f);
    write_f32(UI_SPRITE_SCALE_X, 1.0f);
    write_f32(UI_SPRITE_SCALE_Y, 1.0f);
    *recomp_memory(UI_SPRITE_ALIGN, 1u) = 0u;
}

static void carousel_draw(void)
{
    const uint32_t menu_state = kernel_arg(1u);
    sub_001285F0();
    if (!installed) return;
    const uint32_t saved_eax = recomp_runtime.registers.eax;

    const uint32_t carousel_state = u32(CAROUSEL + 0x08u);
    const int16_t step = read_s16(CAROUSEL + 0x2cu);
    const int16_t total = read_s16(CAROUSEL + 0x2eu);
    float menu_fade = 1.0f;
    if (carousel_state == 5u) {
        menu_fade = total > 0 ? clamp01((float)step / (float)total) : 1.0f;
    } else if (carousel_state == 6u) {
        menu_fade = total > 0 ? clamp01(1.0f - (float)step / (float)total) : 0.0f;
    } else if (carousel_state == 7u) {
        menu_fade = 0.0f;
    }

    const int cursor = (int)*recomp_memory(menu_state + 0x120u, 1u);
    const int visible = (int)u32(CAROUSEL + 0x30u);
    const int stride = (int)u32(CAROUSEL + 0x34u);
    const int center_x = (visible > 0 && stride > 0) ? (visible / 2) * stride + 0x38 + 64 : 360;
    const bool widescreen = (kernel_call_lifted(sub_002BB87E, NULL, 0u) & 1u) != 0u;

    CategoryState *active_cat = category_at(cursor, NULL);
    const bool any_focused = active_cat != NULL && active_cat->count > 1u && carousel_state != 7u;
    for (int c = 0; c < CATEGORY_COUNT; ++c) {
        CategoryState *cat = &categories[c];
        const bool focused = cat->position == cursor && cat->count > 1u && carousel_state != 7u;
        if (focused) {
            cat->open_alpha = clamp01(cat->open_alpha + 0.20f);
        } else if (any_focused) {
            /* Switching directly to another category clears the previous column at once
               so adjacent categories' vertical lists never draw over each other. */
            cat->open_alpha = 0.0f;
            cat->scroll_valid = false;
        } else {
            cat->open_alpha = clamp01(cat->open_alpha - 0.25f);
            if (cat->open_alpha == 0.0f) cat->scroll_valid = false;
        }
        if (cat->open_alpha > 0.0f && menu_fade > 0.0f)
            draw_category_column(cat, center_x, widescreen, menu_fade);
    }
    recomp_runtime.registers.eax = saved_eax;
}

RecompFunction recomp_menu_categories_lookup_manual(uint32_t guest_address)
{
    if (guest_address == CAROUSEL_DRAW_THUNK) return carousel_draw;
    return NULL;
}
