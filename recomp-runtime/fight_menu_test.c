/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fight_menu.h"
#include "runner_assets.h"
#include "kernel_abi.h"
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
static void wr16(uint32_t a, uint16_t v) { memcpy(recomp_memory(a, 2u), &v, 2u); }
static uint8_t rd8(uint32_t a) { return *recomp_memory(a, 1u); }

enum {
    STACK = 0x00100f00u,
    LIST = 0x00df5d18u, COUNT = 0x008a6196u, LIST_POINTER = 0x008a6198u,
    PAGE = 0x008a6188u, STATE = 0x008a6189u, POSITION = 0x008a618bu,
    CONTINUE = 0x008a61acu, OPEN_FLAG = 0x0087ae02u,
    SCREEN = 0x008783b8u, PAD = 0x00a94a78u, PAD_STATE = 0x00a94a70u, PAD_REPEAT = 0x00a94a80u, PAD_STRIDE = 0x30u,
    PLAYER = 0x00878390u, PLAYER_PAD = 0x008a56c0u,
    COLOURS = 0x006e1a74u, COLOURS_ALT = 0x006e1a84u,
    SCALE = 0x003c1a44u,
    BATTLE_MODE = 0x0087cfa0u, TAG_MATCH = 0x0087d49du,
    S_PAD = 0x00eb8656u, S_ROW = 0x00eb865cu, S_CLOSING = 0x00eb865au, S_CLOSED = 0x00eb865fu,
    S_POPUP = 0x00eb866au, S_PROMPT = 0x00eb866bu, S_OPEN = 0x00eb8672u,
};

static int failures;
static void expect(const char *what, int ok)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

static uint32_t hook(uint32_t address, const uint32_t *args, unsigned count)
{
    RecompFunction function = recomp_fight_menu_lookup_manual(address);
    if (function == NULL) function = recomp_runner_assets_lookup_manual(address);
    if (function == NULL) { fprintf(stderr, "no hook %08x\n", address); abort(); }
    const uint32_t saved = recomp_runtime.registers.esp;
    uint32_t esp = saved - 0x40u;
    for (unsigned i = 0; i < count; ++i) wr32(esp + 4u + 4u * i, args[i]);
    wr32(esp, 0u);
    recomp_runtime.registers.esp = esp;
    function();
    if (recomp_runtime.registers.esp != esp + 4u) { fprintf(stderr, "hook %08x left esp off\n", address); abort(); }
    recomp_runtime.registers.esp = saved;
    return recomp_runtime.registers.eax;
}
static uint32_t arg(unsigned i) { return rd32(recomp_runtime.registers.esp + 4u * i); }
static void ret(uint32_t eax) { recomp_runtime.registers.eax = eax; recomp_runtime.registers.esp += 4u; }

/* The game, faked: the pause menu's own list of four entries. */
static const uint8_t GAME_LIST[5] = {0u, 1u, 2u, 3u, 0xffu};
static unsigned online, updates, closes, opens, game_help, game_help_row, hud_draws;
static uint32_t sounds[8], sound_count;
void sub_000DB2F0(void)
{
    wr32(LIST_POINTER, LIST);
    for (unsigned i = 0; i < sizeof GAME_LIST; ++i) *recomp_memory(LIST + i, 1u) = GAME_LIST[i];
    *recomp_memory(COUNT, 1u) = 4u;
    ret(0u);
}
void sub_000DB400(void) { ++updates; ret(0u); }
void sub_000DB280(void) { ++closes; ret(0u); }
void sub_000DBB50(void)
{
    wr32(LIST_POINTER, LIST);
    *recomp_memory(COUNT, 1u) = 4u;
    *recomp_memory(OPEN_FLAG, 1u) = 1u;
    ++opens;
    ret(0u);
}
void sub_00134550(void) { ret(online); }
void sub_000FE450(void) { if (sound_count < 8u) sounds[sound_count++] = arg(1u); ret(0u); }
void sub_000212E0(void) { ret(1u); }
static unsigned resets;
void sub_0006BAA0(void) { ++resets; ret(0u); }
void sub_000B7840(void) { ++game_help; game_help_row = arg(1u); ret(0u); }
void sub_000BA120(void) { ++hud_draws; ret(0u); }
void sub_0006A3E0(void) { ret(0x1234u); }
void sub_000AA970(void) { ret(0x5555u); }
void sub_000AA9B0(void) { ret(0x6666u); }
static uint32_t drawn_texts, drawn_sprites, last_text[16], last_sprite[16];
struct TextFields { uint16_t type, font; uint32_t text; int16_t x, y; uint32_t colour, flags; uint16_t width;
    uint8_t indent, height; uint32_t scale_x, scale_y; };
struct SpriteFields { uint16_t type, mode; uint32_t id, unused; int16_t x, y; uint32_t flags; uint32_t scale_x, scale_y, colour; };
static struct TextFields texts[16];
static struct SpriteFields sprites[16];
void sub_000B20B0(void)
{
    if (drawn_texts < 16u) {
        memcpy(&texts[drawn_texts], recomp_memory(arg(1u), sizeof texts[0]), sizeof texts[0]);
        last_text[drawn_texts] = arg(1u);
    }
    ++drawn_texts;
    ret(0u);
}
void sub_000B1060(void)
{
    if (drawn_sprites < 16u) {
        memcpy(&sprites[drawn_sprites], recomp_memory(arg(1u), sizeof sprites[0]), sizeof sprites[0]);
        last_sprite[drawn_sprites] = arg(1u);
    }
    ++drawn_sprites;
    ret(0u);
}
static uint32_t hook(uint32_t address, const uint32_t *args, unsigned count);
/* The game's pause draw, faked: with game_rows, its four labels and their bars
   by position, through the hooked draws as the lifted code calls them. */
static bool game_rows;
void sub_000B9900(void)
{
    ++updates;
    for (unsigned row = 0u; game_rows && row < 4u; ++row) {
        const uint32_t label = 0x00200000u + 8u * row, desc = 0x00210000u, bar = 0x00210040u;
        *recomp_memory_u16(label) = (uint16_t)('A' + row);
        struct TextFields t = {0x20u, 0x108u, label, 5120, (int16_t)(row * 0x1a0 + 0xae0), 0xffffffffu, 0x10029101u, 0xdcu, 0x40u, 0x30u, 0u, 0u};
        memcpy(recomp_memory(desc, sizeof t), &t, sizeof t);
        hook(0x000b20b0u, (const uint32_t[]){desc, 0u}, 2u);
        for (unsigned half = 0u; half < 2u; ++half) {
            struct SpriteFields b = {0x20u, 0x101u, 0x1018du + half, 0u, 0xf30, (int16_t)(row * 0x1a0 + 0xa90), 0x10000004u, 0u, 0u, 0u};
            memcpy(recomp_memory(bar, sizeof b), &b, sizeof b);
            hook(0x000b1060u, &bar, 1u);
        }
    }
    ret(0u);
}
/* Sparring's menu, faked: its frame opens the menu through the toggle as the
   game's does (0x2928c0 calls 0x291cb0); the toggle closes it in two steps. */
static unsigned sparring_frames, sparring_draws, prompt_seen, plates;
static int32_t plate_args[4][4];
void sub_00291CB0(void)
{
    uint32_t result = 0u;
    if (rd8(S_OPEN) == 0u) *recomp_memory(S_OPEN, 1u) = 1u;
    else if (rd8(S_CLOSING) != 0u) { *recomp_memory(S_CLOSING, 1u) = 0u; *recomp_memory(S_CLOSED, 1u) = 1u; }
    else if (rd8(S_CLOSED) != 0u) { *recomp_memory(S_CLOSED, 1u) = 0u; *recomp_memory(S_OPEN, 1u) = 0u; result = 1u; }
    ret(result);
}
void sub_002928C0(void)
{
    ++sparring_frames;
    if (rd8(S_OPEN) == 0u) { kernel_call_lifted(sub_00291CB0, NULL, 0u); }
    ret(0u);
}
/* sparring_hud_update runs the game's draw itself; the flag picks the actions or the rows draw. */
void sub_00291900(void) { ++sparring_draws; prompt_seen = rd8(S_PROMPT); ret(0u); }
void sub_0028EC10(void)
{
    if (plates < 4u) for (unsigned i = 0u; i < 4u; ++i) plate_args[plates][i] = (int32_t)arg(1u + i);
    ++plates;
    ret(0u);
}
void sub_000AB4E0(void) { ret(0u); }
void sub_000AB460(void) { ret(0u); }
void sub_000A0AE0(void) { ret(0u); }
void recomp_d3d8_invalidate_textures(uint32_t base, uint32_t size) { (void)base; (void)size; }
void recomp_stop(int code, const char *format, ...) { fprintf(stderr, "stop %d: %s\n", code, format); abort(); }

/* The host the runner wires. */
static unsigned photos, quick_opens, quick_inputs, quick_draws;
static bool photo_available = true, quick_up, quick_listed = true;
static bool fake_quick_available(void) { return quick_listed; }
static bool fake_photo_available(void) { return photo_available; }
static uint32_t photo_port = 9u;
static void fake_photo_enter(uint32_t port) { ++photos; photo_port = port; }
static bool quick_can_open = true;
static bool fake_quick_open(void)
{
    if (!quick_can_open) return false;
    ++quick_opens;
    quick_up = true;
    return true;
}
static void fake_quick_input(void) { ++quick_inputs; }
static void fake_quick_draw(void) { ++quick_draws; }
static bool fake_quick_active(void) { return quick_up; }
static void fake_quick_close(void) { quick_up = false; }

static void begin(void)
{
    const uint32_t none = 0u;
    hook(0x000db2f0u, &none, 0u);
}
static void update(void)
{
    const uint32_t none = 0u;
    hook(0x000db400u, &none, 0u);
}
static void draw(void)
{
    const uint32_t args[3] = {0u, PAGE, 0u};
    hook(0x000b9900u, args, 3u);
}
/* A fresh press is in the pressed word and the repeat word both. */
static void press_on(unsigned pad, uint32_t mask)
{
    wr32(PAD + PAD_STRIDE * pad, mask);
    wr32(PAD_REPEAT + PAD_STRIDE * pad, mask);
}
static void press(uint32_t mask) { press_on(0u, mask); }
static void release_all(void)
{
    for (unsigned pad = 0u; pad < 4u; ++pad) {
        wr32(PAD + PAD_STRIDE * pad, 0u);
        wr32(PAD_REPEAT + PAD_STRIDE * pad, 0u);
    }
}
static void release(void) { release_all(); }

static void setup(void)
{
    recomp_runtime.registers.esp = STACK;
    wr16(SCREEN, 640u);
    wr32(SCALE, 0x3f800000u);
    wr32(COLOURS, 0x00ff0000u);
    wr32(COLOURS_ALT, 0x0000ff00u);
    wr32(PLAYER, 0u);
    wr32(PLAYER_PAD, 0u);
    recomp_runner_assets_reset();
    const RecompFightMenuHost host = {fake_photo_available, fake_photo_enter, fake_quick_open,
        fake_quick_input, fake_quick_draw, fake_quick_active, fake_quick_close, fake_quick_available};
    recomp_fight_menu_install(&host);
}

int main(void)
{
    setup();
    expect("clean list", rd32(LIST_POINTER) == 0u && rd8(COUNT) == 0u);

    /* Offline: both entries go before the game's last (QUIT). */
    begin();
    expect("count with both", rd8(COUNT) == 6u);
    expect("game entries kept", rd8(rd32(LIST_POINTER)) == 0u && rd8(rd32(LIST_POINTER) + 2u) == 2u &&
        rd8(rd32(LIST_POINTER) + 5u) == 3u);
    expect("photo id", rd8(rd32(LIST_POINTER) + 3u) == 0x0du);
    expect("quick id", rd8(rd32(LIST_POINTER) + 4u) == 0x0eu);
    expect("terminator", rd8(rd32(LIST_POINTER) + 6u) == 0xffu);

    /* The game's pause_menu_open tail-jumps into begin past the lookup; the
       open hook extends the list its jump left. */
    wr32(LIST_POINTER, LIST);
    *recomp_memory(COUNT, 1u) = 4u;
    hook(0x000dbb50u, NULL, 0u);
    expect("open extends", rd8(COUNT) == 6u && rd8(rd32(LIST_POINTER) + 4u) == 0x0eu);

    /* Online: the game's list is left exactly as built. */
    online = 1u;
    begin();
    expect("online count", rd8(COUNT) == 4u && rd32(LIST_POINTER) == LIST);

    /* No free camera: only QUICK SETTINGS. */
    online = 0u;
    photo_available = false;
    begin();
    expect("quick only", rd8(COUNT) == 5u && rd8(rd32(LIST_POINTER) + 3u) == 0x0eu &&
        rd8(rd32(LIST_POINTER) + 4u) == 3u);
    photo_available = true;

    /* A synctest or rollback run lists neither extra entry (no camera either). */
    quick_listed = false;
    photo_available = false;
    begin();
    expect("nothing added", rd8(COUNT) == 4u && rd32(LIST_POINTER) == LIST);
    quick_listed = true;
    photo_available = true;

    /* Drawing: two labels and their four bars, after the game's draw. */
    begin();
    const unsigned game_updates = updates;
    drawn_texts = drawn_sprites = 0u;
    draw();
    expect("game draw ran", updates == game_updates + 1u);
    expect("two labels", drawn_texts == 2u && drawn_sprites == 4u);
    /* The first is PHOTO MODE at row 3: y = 3 * 0x1a0 + 0xae0, x centred. */
    expect("label text", texts[0].text != 0u && *recomp_memory_u16(texts[0].text) == 'P');
    expect("label place", texts[0].x == 5120 && texts[0].y == 3 * 0x1a0 + 0xae0);
    expect("label flags", texts[0].type == 0x20u && texts[0].font == 0x108u && texts[0].flags == 0x10029101u);
    expect("label colour", texts[0].colour == 0xff7f7f7fu && texts[1].colour == 0xff7f7f7fu);
    expect("quick label", *recomp_memory_u16(texts[1].text) == 'Q' && texts[1].y == 4 * 0x1a0 + 0xae0);
    expect("bars", sprites[0].id == 0x1018du && sprites[1].id == 0x1018eu &&
        sprites[0].y == 3 * 0x1a0 + 0xa90 && sprites[2].y == 4 * 0x1a0 + 0xa90);
    expect("bar colour unselected", sprites[0].colour == 0x80000000u && sprites[1].colour == 0x808c8c8cu);

    /* The game's last row (QUIT) is held back while it draws and drawn below
       the runner's two; its other rows draw as they were. */
    game_rows = true;
    drawn_texts = drawn_sprites = 0u;
    draw();
    expect("game rows", drawn_texts == 6u && drawn_sprites == 12u &&
        *recomp_memory_u16(texts[2].text) == 'C' && texts[2].y == 2 * 0x1a0 + 0xae0);
    expect("rows in order", *recomp_memory_u16(texts[3].text) == 'P' && *recomp_memory_u16(texts[4].text) == 'Q');
    expect("quit below", *recomp_memory_u16(texts[5].text) == 'D' && texts[5].y == 5 * 0x1a0 + 0xae0 &&
        sprites[10].y == 5 * 0x1a0 + 0xa90 && sprites[5].y == 2 * 0x1a0 + 0xa90 &&
        sprites[6].y == 3 * 0x1a0 + 0xa90);
    drawn_texts = 0u;
    hook(0x000b20b0u, (const uint32_t[]){0x00210000u, 0u}, 2u);
    expect("held back only while drawing", drawn_texts == 1u && texts[0].y == 3 * 0x1a0 + 0xae0);
    game_rows = false;

    /* Selecting an added entry brightens its label and bars. */
    *recomp_memory(POSITION, 1u) = 3u;
    drawn_texts = drawn_sprites = 0u;
    draw();
    expect("selected label", texts[0].colour == 0xffffffffu);
    expect("selected bars", sprites[0].colour == 0xffff0000u && sprites[1].colour == 0x0000ff00u);
    release();

    /* The description line: the runner's own for its entries, the game's
       elsewhere. */
    drawn_texts = 0u;
    const uint32_t help_args[2] = {0u, PAGE};
    hook(0x000b7840u, help_args, 2u);
    expect("entry help", drawn_texts == 1u && texts[0].y == 0x1aa0 &&
        *recomp_memory_u16(texts[0].text) == 'T' && game_help == 0u);
    *recomp_memory(POSITION, 1u) = 2u;
    drawn_texts = 0u;
    const uint32_t row_two[2] = {2u, PAGE};
    hook(0x000b7840u, row_two, 2u);
    expect("game help", drawn_texts == 0u && game_help == 1u && game_help_row == 2u);
    *recomp_memory(POSITION, 1u) = 5u;
    const uint32_t row_five[2] = {5u, PAGE};
    hook(0x000b7840u, row_five, 2u);
    expect("quit help", game_help == 2u && game_help_row == 3u);
    *recomp_memory(STATE, 1u) = 1u; /* a confirm prompt: the game's row stands */
    hook(0x000b7840u, row_five, 2u);
    expect("quit help in the list only", game_help == 3u && game_help_row == 5u);
    *recomp_memory(STATE, 1u) = 0u;

    /* The pause menu's own visuals, which QUICK SETTINGS reuses. */
    drawn_sprites = 0u;
    recomp_fight_menu_plate(100, 200, 0xE70, true);
    expect("plate pair", drawn_sprites == 2u && sprites[0].id == 0x1018du && sprites[1].id == 0x1018eu &&
        sprites[0].x == 100 && sprites[0].y == 200 && sprites[0].colour == 0xffff0000u);
    drawn_sprites = drawn_texts = 0u;
    recomp_fight_menu_title(100, 0x8f0, 0x2000, 0x1234u);
    expect("title plate", drawn_sprites == 2u && sprites[0].colour == 0xff1a1a1au &&
        sprites[1].flags == 0x10500005u && sprites[0].x == 100 && sprites[0].y == 0x8f0);
    {
        float stretch;
        memcpy(&stretch, &sprites[0].scale_x, 4u);
        expect("title plate width", stretch > 2.2f && stretch < 2.3f);   /* 0x2000 / 0xE70 */
    }
    expect("title text", drawn_texts == 1u && texts[0].x == 100 + 0xb0 && texts[0].y == 0x930 &&
        texts[0].flags == 0x10011100u);
    drawn_texts = 0u;
    recomp_fight_menu_text(0x1234u, 300, 400, true, RECOMP_FIGHT_TEXT_CENTRE);
    recomp_fight_menu_text(0x1234u, 300, 400, false, RECOMP_FIGHT_TEXT_LEFT);
    recomp_fight_menu_text(0x1234u, 300, 400, false, RECOMP_FIGHT_TEXT_RIGHT);
    expect("centred, left and right text", drawn_texts == 3u && texts[0].flags == 0x10029101u &&
        texts[0].colour == 0xffffffffu && texts[1].flags == 0x10029100u && texts[1].colour == 0xff7f7f7fu &&
        texts[2].flags == 0x10029102u);
    drawn_texts = 0u;
    recomp_fight_menu_description(0x5678u);
    expect("description", drawn_texts == 1u && texts[0].y == 0x1aa0 && texts[0].width == 680u);

    /* The fight HUD stands down while the page is up. */
    quick_up = true;
    const unsigned hud_before = hud_draws;
    hook(0x000ba120u, (const uint32_t[]){0x8847ec}, 1u);
    expect("hud hidden", hud_draws == hud_before);
    quick_up = false;
    hook(0x000ba120u, (const uint32_t[]){0x8847ec}, 1u);
    expect("hud back", hud_draws == hud_before + 1u);

    /* A confirm on PHOTO MODE closes the menu and takes photo mode up. */
    *recomp_memory(POSITION, 1u) = 3u;
    press(0x110u);
    const unsigned before = updates;
    update();
    expect("original update ran", updates == before + 1u);
    expect("confirm sound", sound_count == 1u && sounds[0] == 0x24u);
    expect("continue set", rd32(CONTINUE) == 1u);
    expect("not quick", quick_opens == 0u && photos == 0u);
    release();
    hook(0x000db280u, (const uint32_t[]){1u}, 1u);
    expect("photo entered", photos == 1u && photo_port == 0u);

    /* A confirm on QUICK SETTINGS opens the page and stays paused. */
    wr32(CONTINUE, 0u);
    *recomp_memory(POSITION, 1u) = 4u;
    press(0x110u);
    update();
    release();
    expect("quick opened", quick_opens == 1u && rd32(CONTINUE) == 0u && quick_up);

    /* While the page is open it owns update and draw. */
    const unsigned paused_updates = updates;
    drawn_texts = drawn_sprites = 0u;
    update();
    draw();
    expect("page input", quick_inputs == 1u && updates == paused_updates + 1u);
    expect("page draw", quick_draws == 1u && drawn_texts == 0u && resets == 1u);
    quick_up = false;

    /* A QUICK SETTINGS that cannot open stays silent and leaves the menu as it was. */
    release();
    *recomp_memory(POSITION, 1u) = 4u;
    quick_can_open = false;
    sound_count = 0u;
    press(0x110u);
    update();
    release();
    expect("no page, no sound", sound_count == 0u && quick_opens == 1u && !quick_up);
    quick_can_open = true;

    /* Only the pausing player's pad drives it: here player 1 paused on pad 2. */
    wr32(PLAYER, 1u);
    *recomp_memory(PLAYER_PAD + 1u, 1u) = 2u;
    for (unsigned pad = 0u; pad < 4u; ++pad) if (pad != 2u) {
        press_on(pad, 0x110u);
        update();
        release_all();
    }
    expect("other pads ignored", quick_opens == 1u && sound_count == 0u);
    press_on(2u, 0x110u);
    update();
    release_all();
    expect("pausing pad acts", quick_opens == 2u && quick_up);
    quick_up = false;
    /* PHOTO MODE from that pad hands the camera that pad. */
    *recomp_memory(POSITION, 1u) = 3u;
    press_on(2u, 0x110u);
    update();
    release_all();
    hook(0x000db280u, (const uint32_t[]){1u}, 1u);
    expect("photo on the pausing pad", photos == 2u && photo_port == 2u);
    wr32(CONTINUE, 0u);
    *recomp_memory(POSITION, 1u) = 4u;
    expect("buttons: pausing pad only", (press_on(0u, 0x110u), recomp_fight_menu_buttons()) == 0u);
    release_all();

    /* A held direction repeats in the repeat word alone, not in the fresh presses;
       the d-pad's bits 0 to 3 count until the stick is held, then its 16 to 19. */
    wr32(PAD + PAD_STRIDE * 2u, 0u);
    wr32(PAD_REPEAT + PAD_STRIDE * 2u, 0x8u);
    expect("repeat", recomp_fight_menu_buttons() == 0x8u);
    press_on(2u, 0x10001u);
    expect("d-pad", recomp_fight_menu_buttons() == 0x1u);
    wr32(PAD_STATE + PAD_STRIDE * 2u, 0x10000u);
    expect("stick held", recomp_fight_menu_buttons() == 0x10000u);
    wr32(PAD_STATE + PAD_STRIDE * 2u, 0u);
    release_all();
    wr32(PLAYER, 0u);

    /* The free camera turns off and on while the menu is up (QUICK SETTINGS):
       PHOTO MODE goes and comes back, and the cursor stays on QUICK SETTINGS. */
    begin();
    *recomp_memory(POSITION, 1u) = 4u;
    photo_available = false;
    update();
    expect("photo dropped", rd8(COUNT) == 5u && rd8(rd32(LIST_POINTER) + 3u) == 0x0eu &&
        rd8(rd32(LIST_POINTER) + 4u) == 3u && rd8(rd32(LIST_POINTER) + 5u) == 0xffu && rd8(POSITION) == 3u);
    photo_available = true;
    update();
    expect("photo back", rd8(COUNT) == 6u && rd8(rd32(LIST_POINTER) + 3u) == 0x0du &&
        rd8(rd32(LIST_POINTER) + 4u) == 0x0eu && rd8(POSITION) == 4u);
    drawn_texts = 0u;
    photo_available = false;
    update();
    draw();
    expect("one row drawn", drawn_texts == 1u && texts[0].y == 3 * 0x1a0 + 0xae0);
    photo_available = true;
    update();

    /* Reopening the pause menu: offline once, not online, not while open. */
    const unsigned opens_before = opens;
    wr32(OPEN_FLAG, 0u);
    recomp_fight_menu_reopen_pause();
    expect("pause back", opens == opens_before + 1u);
    recomp_fight_menu_reopen_pause();
    expect("already open", opens == opens_before + 1u);
    wr32(OPEN_FLAG, 0u);
    online = 1u;
    recomp_fight_menu_reopen_pause();
    expect("online stays put", opens == opens_before + 1u);
    online = 0u;

    /* Sparring: its own menu, read on its own pad (1 here, not the pausing
       player's 0), gets the two rows below QUIT (row 8). */
    const uint32_t none = 0u;
    *recomp_memory(BATTLE_MODE, 1u) = 9u;
    *recomp_memory(S_PAD, 1u) = 1u;
    *recomp_memory(S_OPEN, 1u) = 1u;
    *recomp_memory(S_ROW, 1u) = 8u;
    sound_count = 0u;
    press_on(0u, 0x2u);
    expect("sparring: other pad ignored", hook(0x002928c0u, &none, 0u) == 0u && sparring_frames == 1u &&
        rd8(S_ROW) == 8u);
    release_all();
    press_on(1u, 0x2u);
    hook(0x002928c0u, &none, 0u);
    release_all();
    expect("sparring: down from QUIT", rd8(S_ROW) == 9u && sparring_frames == 1u && sound_count == 1u &&
        sounds[0] == 0x23u);
    hook(0x002928c0u, &none, 0u);
    expect("sparring: the game keeps off its rows", rd8(S_ROW) == 9u && sparring_frames == 1u);

    /* The draws are only reached by tail jump from 0x291900, which skips the lookup: hook the caller. */
    expect("sparring: hooks the caller of the draws", recomp_fight_menu_lookup_manual(0x00291900u) != NULL &&
        recomp_fight_menu_lookup_manual(0x002905f0u) == NULL && recomp_fight_menu_lookup_manual(0x0028fc50u) == NULL);

    /* Drawn in a column right of the game's plates (x 0x2a to 0x10a), 30 px apart from slot 4,
       so neither row reaches the footer line (y 426) or the prompt below it. */
    drawn_texts = 0u;
    plates = 0u;
    hook(0x00291900u, &none, 0u);
    expect("sparring: help held back", sparring_draws == 1u && prompt_seen == 2u && rd8(S_PROMPT) == 0u);
    expect("sparring: plates", plates == 2u && plate_args[0][0] == 0x110 && plate_args[0][1] == 100 + 4 * 30 &&
        plate_args[0][3] == 1 && plate_args[1][0] == 0x110 && plate_args[1][1] == 100 + 5 * 30 &&
        plate_args[1][3] == 0);
    expect("sparring: labels", drawn_texts == 3u && *recomp_memory_u16(texts[0].text) == 'P' &&
        texts[0].x == (0x110 + 0xdc) * 16 && texts[0].y == (100 + 4 * 30 + 6) * 16 &&
        texts[0].flags == 0x30031102u && *recomp_memory_u16(texts[1].text) == 'Q' && texts[2].y == 0x1aa0);
    expect("sparring: clear of the game's plates and the footer", plate_args[0][0] >= 0x2a + 0xe0 &&
        plate_args[1][1] + 30 + 13 < 0x1aa0 / 16 && texts[1].y / 16 + 30 + 13 < 0x1aa0 / 16);
    *recomp_memory(TAG_MATCH, 1u) = 1u;
    plates = 0u;
    hook(0x00291900u, &none, 0u);
    *recomp_memory(TAG_MATCH, 1u) = 0u;
    expect("sparring: the column does not move in a tag match", plate_args[0][1] == 100 + 4 * 30);

    /* QUICK SETTINGS owns the frame and draws itself; closing it returns to the row. */
    press_on(1u, 0x2u);
    hook(0x002928c0u, &none, 0u);
    release_all();
    press_on(1u, 0x100u);
    const unsigned opens_then = quick_opens;
    expect("sparring: quick stays paused", hook(0x002928c0u, &none, 0u) == 0u);
    release_all();
    expect("sparring: quick opened", quick_opens == opens_then + 1u && quick_up && sounds[sound_count - 1u] == 0x24u);
    const unsigned inputs_then = quick_inputs, draws_then = quick_draws;
    press_on(1u, 0x100u);
    hook(0x002928c0u, &none, 0u);
    release_all();
    expect("sparring: page input and draw", quick_inputs == inputs_then + 1u && quick_draws == draws_then + 1u &&
        sparring_frames == 1u && quick_opens == opens_then + 1u);
    /* The fight HUD, which holds Sparring's draw, is skipped while the page is up. */
    const unsigned sparring_draws_then = sparring_draws, texts_then = drawn_texts;
    plates = 0u;
    hook(0x000ba120u, (const uint32_t[]){0x8847ec}, 1u);
    expect("sparring: rows hidden under quick page",
        sparring_draws == sparring_draws_then && plates == 0u && drawn_texts == texts_then);
    quick_up = false;
    hook(0x002928c0u, &none, 0u);
    expect("sparring: back on its row", rd8(S_ROW) == 10u && rd8(S_OPEN) == 1u && sparring_frames == 1u);

    /* Wraps both ways; a lost camera moves the cursor up. */
    press_on(1u, 0x2u);
    hook(0x002928c0u, &none, 0u);
    release_all();
    expect("sparring: wraps down", rd8(S_ROW) == 0u);
    press_on(1u, 0x1u);
    hook(0x002928c0u, &none, 0u);
    release_all();
    expect("sparring: wraps up", rd8(S_ROW) == 10u);
    photo_available = false;
    hook(0x002928c0u, &none, 0u);
    expect("sparring: clamped", rd8(S_ROW) == 9u);
    photo_available = true;

    /* PHOTO MODE closes the menu through its toggle and the pause with it; the
       camera's exit puts it back, on the same row. */
    *recomp_memory(S_ROW, 1u) = 9u;
    press_on(1u, 0x100u);
    const unsigned photos_then = photos;
    expect("sparring: photo closes", hook(0x002928c0u, &none, 0u) == 1u && rd8(S_OPEN) == 0u);
    release_all();
    hook(0x000db280u, (const uint32_t[]){1u}, 1u);
    expect("sparring: photo entered", photos == photos_then + 1u && photo_port == 1u);
    wr32(OPEN_FLAG, 0u);
    recomp_fight_menu_reopen_pause();
    hook(0x002928c0u, &none, 0u);
    expect("sparring: menu back", rd8(S_OPEN) == 1u && sparring_frames == 2u && rd8(S_ROW) == 9u);

    /* B closes it from the runner's rows, as from the game's. */
    press_on(1u, 0x200u);
    expect("sparring: B closes", hook(0x002928c0u, &none, 0u) == 1u && rd8(S_OPEN) == 0u &&
        sounds[sound_count - 1u] == 0x29u);
    release_all();
    *recomp_memory(BATTLE_MODE, 1u) = 0u;

    /* The labels are runner text, in the game's language. */
    uint32_t text = 0u;
    expect("photo text", recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_FIGHT_PHOTO, 1u, &text) &&
        *recomp_memory_u16(text) == 'P');
    expect("quick text", recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_FIGHT_QUICK, 1u, &text) &&
        *recomp_memory_u16(text) == 'Q');

    if (failures == 0) printf("fight menu: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
