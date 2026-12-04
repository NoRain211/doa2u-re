/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "menu_categories.h"
#include "menu_quit.h"
#include "quit_icon.h"
#include "runner_assets.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Guest memory in 64 KiB pages, made on first touch. */
RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint8_t *pages[0x4000000u >> 16];
uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address >= 0x4000000u || width > 0x10000u || ((address + width - 1u) >> 16) != (address >> 16)) {
        fprintf(stderr, "bad access %08x+%zu\n", address, width);
        abort();
    }
    uint8_t **page = &pages[address >> 16];
    if (*page == NULL) *page = calloc(1u, 0x10000u);
    return *page + (address & 0xffffu);
}
uint32_t *recomp_memory_u32_checked(uint32_t address) { return (uint32_t *)(void *)recomp_memory(address, 4u); }
static uint32_t rd32(uint32_t a) { return *recomp_memory_u32(a); }
static void wr32(uint32_t a, uint32_t v) { *recomp_memory_u32(a) = v; }
static uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, recomp_memory(a, 2u), 2u); return v; }
static void wr16(uint32_t a, uint16_t v) { memcpy(recomp_memory(a, 2u), &v, 2u); }
static float rd_f32(uint32_t a) { float v; memcpy(&v, recomp_memory(a, 4u), 4u); return v; }
static void wr_f32(uint32_t a, float v) { memcpy(recomp_memory(a, 4u), &v, 4u); }

enum {
    STACK = 0x00100f00u,
    SCENE_CTX = 0x00110000u,
    MENU_TABLE = 0x006e20a0u,
    MENU_COUNT = 0x006e2260u,
    PAD_SLOTS = 0x006e2264u,
    MENU_CONTEXT = 0x00df5698u,
    PLAYER_STATES = 0x00df56b0u,
    SELECTED_MODE = 0x00df57b4u,
    MENU_CURSOR = 0x00df57b8u,
    MENU_LIST = 0x00df5d18u,
    CAROUSEL = 0x00df5d28u,
    UI_SPRITE_ALIGN = 0x0088ee94u,
    UI_SPRITE_ALPHA = 0x008a098cu,
    UI_SPRITE_SCALE_X = 0x008a0990u,
    UI_SPRITE_SCALE_Y = 0x008a0994u,
    FRAME_STEP_FLOAT = 0x008a56e8u,
};

static int failures;
static void expect(const char *what, int ok)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

static uint32_t hook(uint32_t address, const uint32_t *args, unsigned count)
{
    RecompFunction fn = recomp_menu_quit_lookup_manual(address);
    if (fn == NULL) fn = recomp_menu_categories_lookup_manual(address);
    if (fn == NULL) fn = recomp_runner_assets_lookup_manual(address);
    if (fn == NULL) { fprintf(stderr, "no hook %08x\n", address); abort(); }
    const uint32_t saved = recomp_runtime.registers.esp;
    uint32_t esp = saved - 0x40u;
    for (unsigned i = 0u; i < count; ++i) wr32(esp + 4u + 4u * i, args[i]);
    wr32(esp, 0u);
    recomp_runtime.registers.esp = esp;
    fn();
    if (recomp_runtime.registers.esp != esp + 4u) { fprintf(stderr, "hook %08x left esp off\n", address); abort(); }
    recomp_runtime.registers.esp = saved;
    return recomp_runtime.registers.eax;
}
static uint32_t arg(unsigned i) { return rd32(recomp_runtime.registers.esp + 4u * i); }
static void ret(uint32_t eax) { recomp_runtime.registers.eax = eax; recomp_runtime.registers.esp += 4u; }

/* ---- Faked game state & callbacks ------------------------------------- */

static unsigned invalidated;
void recomp_d3d8_invalidate_textures(uint32_t base, uint32_t size) { (void)base; (void)size; ++invalidated; }
void recomp_stop(int code, const char *format, ...) { fprintf(stderr, "stop %d: %s\n", code, format); abort(); }

static bool fake_up, fake_down, fake_widescreen;
static int horizontal_delta_this_frame;
static bool confirm_this_frame;
static unsigned move_sfx_count;
static uint32_t last_sfx, last_help_text;
static unsigned pc_opens, jukebox_opens;

typedef struct DrawRecord {
    uint32_t sprite;
    int x, y;
    uint8_t layer, align;
    float scale_x, scale_y, alpha;
} DrawRecord;
static DrawRecord draws[64];
static unsigned draw_count;

void sub_000212E0(void) { ret(1u); }
void sub_0006A3E0(void) { ret(0x200000u + arg(1u)); } /* distinct fake text pointer per help id */
void sub_000AA970(void) { ret(0x5555u); }
void sub_000AA9B0(void) { ret(0x6666u); }
void sub_000FED70(void) { ret(0u); }
void sub_00127840(void) { ret(0u); }
void sub_001285F0(void) { ret(0u); }
void sub_002BB87E(void) { ret(fake_widescreen ? 1u : 0u); }
void sub_0011B3F0(void) { ret(fake_up ? 1u : 0u); }
void sub_0011B450(void) { ret(fake_down ? 1u : 0u); }
void sub_000FE450(void) { last_sfx = arg(1u); ++move_sfx_count; ret(0u); }
void sub_000A0920(void) { last_help_text = arg(3u); ret(0u); }

void sub_00075A50(void)
{
    const uint32_t pair = arg(1u);
    if (draw_count < 64u) {
        const uint32_t packed = rd32(pair + 4u);
        DrawRecord *r = &draws[draw_count++];
        r->sprite = rd32(pair);
        r->x = (int32_t)(packed << 20) >> 20;
        r->y = (int32_t)(packed << 8) >> 20;
        r->layer = (uint8_t)(packed >> 24);
        r->align = *recomp_memory(UI_SPRITE_ALIGN, 1u);
        r->scale_x = rd_f32(UI_SPRITE_SCALE_X);
        r->scale_y = rd_f32(UI_SPRITE_SCALE_Y);
        r->alpha = rd_f32(UI_SPRITE_ALPHA);
    }
    ret(0u);
}

void sub_00134330(void)
{
    for (unsigned i = 0u; i < 16u; ++i) *recomp_memory(MENU_LIST + i, 1u) = (uint8_t)i;
    *recomp_memory(MENU_COUNT, 1u) = 16u;
    ret(0u);
}
void sub_001343A0(void)
{
    const uint8_t pos = (uint8_t)arg(1u);
    const uint8_t idx = *recomp_memory(MENU_LIST + pos, 1u);
    ret(MENU_TABLE + (uint32_t)idx * 28u);
}
void sub_001343D0(void)
{
    const uint8_t pos = *recomp_memory(arg(1u) + 0x120u, 1u);
    const uint8_t idx = *recomp_memory(MENU_LIST + pos, 1u);
    ret(rd32(MENU_TABLE + (uint32_t)idx * 28u));
}
void sub_001345C0(void)
{
    switch (arg(1u)) {
    case 1u: ret(0x95u); return;
    case 2u: ret(0x96u); return;
    case 3u: ret(0x97u); return;
    case 4u: ret(0x98u); return;
    case 6u: ret(0x9au); return;
    case 8u: ret(0x9bu); return;
    case 9u: ret(0x9du); return;
    case 0x0au: ret(0xa0u); return;
    case 0x0bu: ret(0x9eu); return;
    case 0x15u: ret(0xa3u); return;
    case 0x16u: ret(0x9cu); return;
    case 0x17u: ret(0x9fu); return;
    case 0x18u: ret(0xc9u); return;
    default: ret(0x94u); return;
    }
}
void sub_0013B850(void)
{
    const uint32_t saved = recomp_runtime.registers.esp;
    if (horizontal_delta_this_frame != 0) {
        const uint8_t count = *recomp_memory(MENU_COUNT, 1u);
        uint8_t *cur = recomp_memory(MENU_CURSOR, 1u);
        *cur = (uint8_t)((*cur + count + horizontal_delta_this_frame) % count);
    }
    if (confirm_this_frame) {
        const uint32_t leave[3] = {2u, 20u, 0u}, sfx = 0x24u;
        recomp_runtime.registers.ecx = CAROUSEL;
        hook(0x00127840u, leave, 3u);
        hook(0x000fed70u, &sfx, 1u);
    }
    recomp_runtime.registers.esp = saved;
    ret(1u);
}

static uint32_t swizzle(uint32_t x, uint32_t y)
{
    uint32_t index = 0u, bit = 0u, w = 256u, h = 256u;
    while (w > 1u || h > 1u) {
        if (w > 1u) { index |= (x & 1u) << bit++; x >>= 1; w >>= 1; }
        if (h > 1u) { index |= (y & 1u) << bit++; y >>= 1; h >>= 1; }
    }
    return index;
}

static void populate_game_menu_table(void)
{
    static const uint32_t ITEMS[16][4] = {
        {0x00u, 0x70008u, 0x60000u, 0x60010u}, /* Story */
        {0x01u, 0x7000bu, 0x60001u, 0x60011u}, /* Time Attack */
        {0x02u, 0x7000cu, 0x60002u, 0x60012u}, /* Survival */
        {0x03u, 0x7000du, 0x70004u, 0x70006u}, /* Tag Battle */
        {0x04u, 0x7000fu, 0x60003u, 0x60013u}, /* Team Battle */
        {0x05u, 0x70011u, 0x70005u, 0x70007u}, /* Versus */
        {0x06u, 0x70015u, 0x60004u, 0x60014u}, /* Sparring */
        {0x08u, 0x70013u, 0x6000cu, 0x6001cu}, /* Watch */
        {0x16u, 0x7000au, 0x6000du, 0x6001du}, /* User */
        {0x09u, 0x70012u, 0x6000bu, 0x6001bu}, /* Replay */
        {0x0bu, 0x70016u, 0x60009u, 0x60019u}, /* Collection */
        {0x17u, 0x7000eu, 0x6000au, 0x6001au}, /* CG Gallery */
        {0x0au, 0x70009u, 0x60006u, 0x60016u}, /* Settings */
        {0x18u, 0x70017u, 0x6000fu, 0x6001fu}, /* Ranking */
        {0x12u, 0x70014u, 0x60008u, 0x60018u}, /* DOA Online */
        {0x15u, 0x70010u, 0x6000eu, 0x6001eu}, /* Booster */
    };
    for (unsigned i = 0u; i < 16u; ++i)
        for (unsigned j = 0u; j < 4u; ++j)
            wr32(MENU_TABLE + i * 28u + j * 4u, ITEMS[i][j]);
}

/* Fake group-7 art: all label sprites present; 0x7000f (TEAM BATTLE) has two
   inked words bridged by dark outline pixels to verify second-word extraction. */
static void make_menu_art(void)
{
    const uint32_t defs = 0x00200000u, entries = 0x00210000u, texture = 0x00220000u, palette = 0x00221000u,
                   pixels = 0x00230000u, colours = 0x00240000u;
    wr32(0x00686698u + 4u * 7u, defs);
    wr32(0x0067ce78u + 4u * 7u, entries);
    for (unsigned i = 0u; i < 0x20u; ++i) {
        const int16_t rect[4] = {0, (int16_t)(i == 0x0fu ? 0 : 24), (int16_t)(i == 0x0fu ? 150 : 200),
            (int16_t)(i == 0x0fu ? 24 : 48)};
        memcpy(recomp_memory(defs + 12u * i, 8u), rect, 8u);
        wr16(defs + 12u * i + 8u, 2u);
        wr16(defs + 12u * i + 10u, 7u);
    }
    wr32(entries + 8u * 2u, texture);
    wr32(entries + 8u * 2u + 4u, palette);
    wr32(texture + 4u, pixels);
    wr32(texture + 12u, 8u << 24 | 8u << 20 | 1u << 16 | 0x0bu << 8 | 0x2au);
    wr32(palette + 4u, colours);
    wr32(colours + 4u, 0xffe0e0e0u);
    wr32(colours + 8u, 0xc0202020u); /* dark outline */
    for (unsigned a = 1u; a <= 8u; ++a) wr32(colours + 4u * (8u + a), (a * 16u) << 24 | 0x231f1fu);
    wr32(colours + 4u * 20u, 0xffa8a8a8u);
    for (uint32_t y = 0u; y < 24u; ++y) {
        for (uint32_t x = 0u; x < 150u; ++x) {
            const float u = (float)x - 0.25f * (float)(23 - (int)y) + 6.0f;
            const bool in_w1 = u >= 10.0f && u < 56.0f;
            const bool in_w2 = u >= 66.0f && u < 134.0f;
            const bool in_gap = u >= 56.0f && u < 66.0f;
            const uint8_t px = (y >= 2u && y < 16u) ? (in_w1 || in_w2 ? 1u : in_gap ? 2u : 0u) : 0u;
            *recomp_memory(pixels + swizzle(x, y), 1u) = px;
        }
    }
    /* Rows 24..47: inked letter band for all other group-7 word sprites (EXTRAS, PC SETTINGS, JUKEBOX). */
    for (uint32_t y = 24u; y < 48u; ++y)
        for (uint32_t x = 0u; x < 200u; ++x)
            *recomp_memory(pixels + swizzle(x, y), 1u) = (uint8_t)((y - 24u) >= 2u && (y - 24u) < 16u ? 1u : 0u);
}

static void fake_pc_request(void) { ++pc_opens; }
static void fake_jukebox_request(void) { ++jukebox_opens; }

static uint32_t step_update(void)
{
    const uint32_t ctx = SCENE_CTX;
    return hook(0x0013b850u, &ctx, 1u);
}

static void step_draw(void)
{
    draw_count = 0u;
    const uint32_t menu = MENU_CONTEXT;
    hook(0x0012b610u, &menu, 1u);
}

int main(void)
{
    recomp_runtime.registers.esp = STACK;

    /* 1. Battle & Extras icons: opaque bright centre, clear corners, narrower at 0.75 squeeze. */
    static uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE], alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE];
    static uint8_t wide_grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE], wide_alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE];
    recomp_battle_icon_draw(1.0f, grey, alpha);
    expect("battle icon centre opaque", alpha[60 * 128 + 64] == 255u && grey[60 * 128 + 64] > 150u);
    expect("battle icon corners clear", alpha[0] == 0u && alpha[127 * 128 + 127] == 0u);
    recomp_battle_icon_draw(0.75f, wide_grey, wide_alpha);
    unsigned plain = 0u, narrow = 0u;
    for (unsigned i = 0u; i < 128u * 128u; ++i) { plain += alpha[i] > 128u; narrow += wide_alpha[i] > 128u; }
    expect("battle wide icon narrower", narrow * 10u < plain * 8u && narrow * 10u > plain * 6u);

    recomp_extras_icon_draw(1.0f, grey, alpha);
    expect("extras icon gallery frame and note opaque",
        alpha[70 * 128 + 64] == 255u && alpha[98 * 128 + 92] == 255u && grey[98 * 128 + 92] > 150u);
    expect("extras icon corners clear", alpha[0] == 0u && alpha[127 * 128 + 127] == 0u);
    recomp_extras_icon_draw(0.75f, wide_grey, wide_alpha);
    plain = narrow = 0u;
    for (unsigned i = 0u; i < 128u * 128u; ++i) { plain += alpha[i] > 128u; narrow += wide_alpha[i] > 128u; }
    expect("extras wide icon narrower", narrow * 10u < plain * 8u && narrow * 10u > plain * 6u);

    recomp_settings_icon_draw(1.0f, grey, alpha);
    expect("settings icon panel opaque and corners clear",
        alpha[39 * 128 + 48] == 255u && grey[39 * 128 + 48] > 150u && alpha[0] == 0u);

    /* 2. Install menu_quit + menu_categories and condense all 19 entries down to 7:
       STORY > VERSUS > BATTLE > DOA ONLINE > SETTINGS > BONUS > QUIT GAME. */
    populate_game_menu_table();
    recomp_runner_assets_reset();
    recomp_menu_quit_set_pc_settings(fake_pc_request);
    recomp_menu_quit_set_jukebox(fake_jukebox_request);
    recomp_menu_quit_install();
    const unsigned before_cat = invalidated;
    recomp_menu_categories_install(recomp_menu_picture_palette());
    /* Battle (2) + Settings (2) + Bonus (2) = 6 custom category pictures drawn. */
    expect("category pictures drawn", invalidated == before_cat + 6u);

    const uint32_t none = 0u;
    hook(0x00134330u, &none, 1u);
    /* STORY, VERSUS, BATTLE, DOA ONLINE, SETTINGS, BONUS, QUIT GAME = 7 slots. */
    expect("condensed count is 7", *recomp_memory(MENU_COUNT, 1u) == 7u);
    const uint32_t menu_arg = MENU_CONTEXT;
    const uint32_t expected_top_modes[7] = {0u, 5u, 1u, 18u, 10u, 8u, 19u};
    for (uint8_t p = 0u; p < 7u; ++p) {
        *recomp_memory(MENU_CURSOR, 1u) = p;
        expect("horizontal slot mode", hook(0x001343d0u, &menu_arg, 1u) == expected_top_modes[p]);
    }

    /* Category entries and labels. */
    make_menu_art();
    uint32_t pos = 2u;
    const uint32_t battle_entry = hook(0x001343a0u, &pos, 1u);
    expect("battle entry sprites",
        rd32(battle_entry + 4u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BATTLE_LABEL) &&
        rd32(battle_entry + 8u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BATTLE_PICTURE) &&
        rd32(battle_entry + 12u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BATTLE_WIDE));
    const uint32_t battle_label = recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BATTLE_LABEL);
    const uint16_t battle_w = rd16(hook(0x000aa970u, &battle_label, 1u) + 4u);
    expect("battle second-word label width", battle_w >= 70u && battle_w <= 96u);

    pos = 4u;
    const uint32_t settings_entry = hook(0x001343a0u, &pos, 1u);
    expect("settings category uses native label and distinct pictures",
        rd32(settings_entry + 4u) == 0x70009u &&
        rd32(settings_entry + 8u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_SETTINGS_PICTURE) &&
        rd32(settings_entry + 12u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_SETTINGS_WIDE));

    pos = 5u;
    const uint32_t bonus_entry = hook(0x001343a0u, &pos, 1u);
    expect("bonus entry sprites",
        rd32(bonus_entry + 4u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BONUS_LABEL) &&
        rd32(bonus_entry + 8u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BONUS_PICTURE) &&
        rd32(bonus_entry + 12u) == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BONUS_WIDE));
    const uint32_t bonus_label = recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_BONUS_LABEL);
    const uint16_t bonus_w = rd16(hook(0x000aa970u, &bonus_label, 1u) + 4u);
    expect("bonus label width", bonus_w >= 65u && bonus_w <= 128u);

    /* 3. BATTLE (pos 2) vertical navigation: 5 modes cycling with wrap and persistence. */
    wr32(SCENE_CTX + 0x20u, 1u);
    wr_f32(FRAME_STEP_FLOAT, 1.0f);
    *recomp_memory(PAD_SLOTS + 2u, 1u) = 1u;
    wr32(PLAYER_STATES + 0x20u, 0u);
    wr32(CAROUSEL + 0x08u, 0u);
    wr32(CAROUSEL + 0x30u, 5u);
    wr32(CAROUSEL + 0x34u, 0x78u);
    *recomp_memory(MENU_CURSOR, 1u) = 2u;

    const uint32_t battle_modes[5] = {2u, 3u, 4u, 6u, 1u};
    const uint32_t battle_helps[5] = {150u, 151u, 152u, 154u, 149u};
    fake_down = true;
    for (unsigned i = 0u; i < 5u; ++i) {
        expect("update preserves eax", step_update() == 1u);
        expect("battle down advances sub-mode",
            hook(0x001343d0u, &menu_arg, 1u) == battle_modes[i] &&
            rd32(SELECTED_MODE) == battle_modes[i] &&
            last_sfx == 0x23u &&
            last_help_text == 0x200000u + battle_helps[i]);
    }
    fake_down = false;
    fake_up = true;
    step_update();
    fake_up = false;
    expect("battle up wraps to Sparring", hook(0x001343d0u, &menu_arg, 1u) == 6u);
    hook(0x00134330u, &none, 1u);
    expect("rebuild remembers Sparring", hook(0x001343d0u, &menu_arg, 1u) == 6u);

    /* 4. BATTLE drawing: 4 icons displayed, affixed around y=168, widescreen switches to wide icons. */
    *recomp_memory(MENU_CURSOR, 1u) = 2u;
    fake_widescreen = false;
    for (int f = 0; f < 6; ++f) step_draw();
    expect("battle draws 4 visible slots (8 sprites)", draw_count == 8u);
    expect("battle 4 items affixed around y=168",
        draws[0].sprite == 0x60001u && draws[0].x == 360 && draws[0].y == 214 && draws[0].align == 0x05u &&
        draws[2].sprite == 0x60002u && draws[2].y == 260 &&
        draws[4].sprite == 0x60003u && draws[4].y == 122 &&
        draws[6].sprite == 0x60004u && draws[6].y == 168);
    expect("centre Sparring enlarged and bright",
        draws[6].scale_x > draws[0].scale_x + 0.10f &&
        draws[6].alpha > 0.95f && draws[0].alpha < 0.55f &&
        draws[7].sprite == 0x70015u && draws[7].align == 0x04u && draws[7].y == 170);
    fake_widescreen = true;
    step_draw();
    expect("widescreen uses wide icons", draw_count == 8u && draws[0].sprite == 0x60011u && draws[6].sprite == 0x60014u);
    fake_widescreen = false;

    /* 5. SETTINGS (pos 4): 3 modes (Settings 0x0a, PC Settings, User 0x16), confirm routes correctly. */
    *recomp_memory(MENU_CURSOR, 1u) = 4u;
    const uint32_t opt_mode = 0x0au;
    expect("settings item uses game options help", hook(0x001345c0u, &opt_mode, 1u) == 0xa0u);
    confirm_this_frame = true;
    step_update();
    confirm_this_frame = false;
    expect("confirming game Settings does not open PC Settings", pc_opens == 0u);

    fake_down = true;
    step_update();
    fake_down = false;
    expect("settings down selects PC Settings",
        hook(0x001343d0u, &menu_arg, 1u) == 0x0au &&
        hook(0x001345c0u, &opt_mode, 1u) == RECOMP_RUNNER_TEXT_PC_MENU);
    for (int f = 0; f < 25; ++f) step_draw();
    expect("settings draws all 3 items with PC Settings at y=168",
        draw_count == 6u &&
        draws[0].sprite == 0x60006u && draws[0].y == 122 &&
        draws[2].sprite == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_PC_PICTURE) && draws[2].y == 168 &&
        draws[4].sprite == 0x6000du && draws[4].y == 214);
    confirm_this_frame = true;
    step_update();
    confirm_this_frame = false;
    expect("confirming PC Settings triggers pc_request", pc_opens == 1u);

    fake_down = true;
    step_update();
    fake_down = false;
    expect("settings down reaches User Profile", hook(0x001343d0u, &menu_arg, 1u) == 0x16u);

    /* 6. BONUS (pos 5): Watch -> Replay -> Ranking -> Collection -> CG Gallery -> Jukebox -> Booster -> Watch. */
    *recomp_memory(MENU_CURSOR, 1u) = 5u;
    const uint32_t bonus_modes[7] = {9u, 24u, 11u, 23u, 10u, 21u, 8u};
    fake_down = true;
    for (unsigned i = 0u; i < 7u; ++i) {
        step_update();
        expect("bonus cycles all 7 modes", hook(0x001343d0u, &menu_arg, 1u) == bonus_modes[i]);
        if (i == 4u) {
            const uint32_t opt = 0x0au;
            expect("bonus jukebox help", hook(0x001345c0u, &opt, 1u) == RECOMP_RUNNER_TEXT_JUKEBOX);
            fake_down = false;
            confirm_this_frame = true;
            step_update();
            confirm_this_frame = false;
            expect("bonus jukebox confirm triggers request", jukebox_opens == 1u && pc_opens == 1u);
            fake_down = true;
        }
    }
    fake_down = false;
    /* Switching directly from SETTINGS to BONUS never draws both columns at once. */
    step_draw();
    expect("bonus draws 4 visible slots (8 sprites) without overlap", draw_count == 8u);

    /* Live logon removes Jukebox from BONUS at next build without leaving a standalone slot:
       selecting Jukebox falls back to Watch (never silently jumping to Booster),
       while selecting Booster follows Booster to its new index. */
    *recomp_memory(MENU_CURSOR, 1u) = 5u;
    fake_down = true;
    for (unsigned i = 0u; i < 5u; ++i) step_update(); /* Watch -> ... -> Jukebox (index 5) */
    fake_down = false;
    expect("bonus selected jukebox before logon", recomp_menu_categories_is_jukebox_selected(5));
    recomp_menu_quit_set_jukebox(NULL);
    hook(0x00134330u, &none, 1u);
    expect("count stays 7 when jukebox disabled", *recomp_memory(MENU_COUNT, 1u) == 7u);
    expect("removing selected jukebox falls back to Watch",
        hook(0x001343d0u, &menu_arg, 1u) == 8u && !recomp_menu_categories_is_jukebox_selected(5));
    fake_down = true;
    for (unsigned i = 0u; i < 5u; ++i) step_update(); /* Watch -> ... -> Booster (0x15) */
    fake_down = false;
    expect("bonus selected booster without jukebox", hook(0x001343d0u, &menu_arg, 1u) == 21u);
    recomp_menu_quit_set_jukebox(fake_jukebox_request);
    hook(0x00134330u, &none, 1u);
    expect("re-enabling jukebox preserves Booster by identity",
        hook(0x001343d0u, &menu_arg, 1u) == 21u && !recomp_menu_categories_is_jukebox_selected(5));
    recomp_menu_quit_set_jukebox(NULL);
    hook(0x00134330u, &none, 1u);
    expect("removing jukebox preserves Booster by identity", hook(0x001343d0u, &menu_arg, 1u) == 21u);
    fake_down = true;
    step_update(); /* Booster wraps to Watch (8) */
    for (unsigned i = 0u; i < 6u; ++i) step_update(); /* 6 modes wrap back to Watch (8) */
    fake_down = false;
    expect("bonus wraps in 6 without jukebox", hook(0x001343d0u, &menu_arg, 1u) == 8u);
    recomp_menu_quit_set_jukebox(fake_jukebox_request);
    hook(0x00134330u, &none, 1u);

    /* Rejected build (count == 0) clears stale category positions. */
    *recomp_memory(MENU_COUNT, 1u) = 0u;
    recomp_menu_categories_on_build();
    expect("rejected build clears category positions",
        recomp_menu_categories_entry(2u) == 0u &&
        recomp_menu_categories_entry(4u) == 0u &&
        recomp_menu_categories_entry(5u) == 0u);
    hook(0x00134330u, &none, 1u);

    /* 8. Guards & fades. */
    const unsigned sfx_before_guards = move_sfx_count;
    fake_down = true;
    wr32(SCENE_CTX + 0x20u, 2u);
    step_update();
    wr32(SCENE_CTX + 0x20u, 1u);
    wr32(CAROUSEL + 0x08u, 6u);
    step_update();
    wr32(CAROUSEL + 0x08u, 0u);
    horizontal_delta_this_frame = 1;
    step_update();
    horizontal_delta_this_frame = 0;
    *recomp_memory(MENU_CURSOR, 1u) = 0u; /* Story */
    step_update();
    fake_down = false;
    expect("guards prevent unintended vertical moves", move_sfx_count == sfx_before_guards);

    wr32(CAROUSEL + 0x08u, 7u);
    step_draw();
    expect("carousel state 7 draws nothing", draw_count == 0u);
    wr32(CAROUSEL + 0x08u, 0u);
    for (int f = 0; f < 6; ++f) step_draw();
    expect("unfocused categories fade out", draw_count == 0u);

    if (failures == 0) printf("menu categories: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
