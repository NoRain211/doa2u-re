/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pc_settings.h"
#include "button_config.h"
#include "input_host_win32.h"
#include "jukebox.h"
#include "rebind.h"
#include "rebind_art.h"
#include "runner_assets.h"
#include "xbox_memory_layout.h"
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
        if (address < 0x4000000u && address + width <= 0x4000000u && width <= 0x10000u) {
            /* Spans two pages: keep them adjacent by allocating as one block is not
               possible, so tests keep their accesses inside a page. */
        }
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

enum {
    CURSORS = 0x00df4ac8u, DEPTH = 0x00df4ad4u, PAGE = 0x00df4ad8u, CONTROLLER_STATE = 0x00df4adcu,
    STACK = 0x00100f00u,
};

/* What a call to a hook looks like: arguments above a return address. */
static uint32_t hook(uint32_t address, const uint32_t *args, unsigned count)
{
    RecompFunction function = recomp_pc_settings_lookup_manual(address);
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

/* ---- The game, as far as the hooks see it -------------------------------- */
static unsigned language = 1u;
static int nav_delta, step_delta;
static uint8_t back_pressed, confirm_pressed;
static unsigned scene, left_options, original_update, invalidated;
typedef struct { uint32_t id, x, y, color; } Drawn;
static Drawn drawn[64];
static unsigned drawn_count;
static uint32_t help_page, help_cursor, help_text;
static uint32_t labels[16], values[16], label_count, value_count, cursor_marks;
/* Each label's and value's text as the draw read it: a controller row's buffer is clear afterwards. */
static char label_str[16][40], value_str[16][40];
static void snapshot(char *out, uint32_t text)
{
    unsigned n = 0u;
    for (; n < 39u && rd16(text + 2u * n) != 0u; ++n) out[n] = (char)rd16(text + 2u * n);
    out[n] = '\0';
}
/* Each 0x91440 call of a draw: its labels, their count and its cursor. */
static uint32_t label_lists[2][16], label_list_counts[2], label_cursors[2], label_calls;

void sub_0011CFC0(void) { ++original_update; ret(1u); }
static unsigned options_inits;
void sub_0011AFD0(void) { ++options_inits; ret(0u); }
void sub_0011AC90(void) { ret(4u); }
void sub_0011AD10(void) { ret(4u); }
void sub_0011B8D0(void)
{
    const uint32_t cursor = arg(1u), count = arg(2u);
    wr16(cursor, (uint16_t)((rd16(cursor) + count + (unsigned)nav_delta) % count));
    ret(nav_delta > 0 ? 1u : nav_delta < 0 ? 0xffffffffu : 0u);
}
void sub_0011BCA0(void) { ret(back_pressed); }
void sub_0011BDA0(void) { ret(confirm_pressed); }
void sub_0011B9F0(void)
{
    /* As 0x11b9f0: wrap through count choices, or stop at 0 and count. */
    const uint32_t value = arg(1u), count = arg(2u), wrap = arg(3u);
    const int next = (int)rd16(value) + step_delta;
    wr16(value, (uint16_t)(wrap ? (uint32_t)(next + (int)count) % count
                                : (uint32_t)(next < 0 ? 0 : next > (int)count ? (int)count : next)));
    ret(0u);
}
/* The game's volume setters and its profile's Music, S.E. and Voice bytes. */
enum { PROFILE_POINTER = 0x0087cfa8u, PROFILE = 0x00340000u };
static uint32_t volume_set[3] = {999u, 999u, 999u};
void sub_000FD5D0(void) { volume_set[0] = arg(1u); ret(0u); }
void sub_000FE8B0(void) { volume_set[1] = arg(1u); ret(0u); }
void sub_000FE900(void) { volume_set[2] = arg(1u); ret(0u); }
void sub_0011CF20(void) { ret(7u); }
static unsigned scene_leaves;
void sub_00134950(void) { ++scene_leaves; ret(0u); }
void sub_00134F50(void) { scene = arg(1u); ret(0u); }
void sub_00020A70(void) { ++left_options; ret(0u); }
void sub_000212E0(void) { ret(language); }
void sub_00097830(void)
{
    if (drawn_count < 64u) drawn[drawn_count++] = (Drawn){arg(1u), arg(2u), arg(3u), arg(6u)};
    ret(0u);
}
/* The top list as 0x95a70 draws it: a glow at the cursor and seven rows. */
void sub_00095A70(void)
{
    const uint32_t white[6] = {0x3000du, 0x3000du, 0x3001bu, 0x30029u, 0x30045u, 0x30037u};
    const uint32_t glow[6] = {0x30006u, 0x30006u, 0x30014u, 0x30022u, 0x3003eu, 0x30030u};
    const uint32_t cursor = rd16(CURSORS);
    const uint32_t g[9] = {glow[language] + cursor, 0xf6u, 0x56u + cursor * 26u, 3u, 0u, 0xffffffu, 0x3f800000u, 2u, 0u};
    hook(0x00097830u, g, 9u);
    for (uint32_t row = 0u; row < 7u; ++row) {
        const uint32_t w[9] = {white[language] + row, 0xf0u, 0x5du + row * 26u, 3u, 0u,
            row == cursor ? 0xffffffu : 0x808080u, 0x3f800000u, 2u, 0u};
        hook(0x00097830u, w, 9u);
    }
    ret(1u);
}
void sub_00091560(void)
{
    help_page = arg(1u);
    help_cursor = arg(2u);
    const uint32_t message[2] = {0xc4u + help_cursor, 0xffu};
    help_text = hook(0x0006a3e0u, message, 2u);
    ret(0u);
}
/* The game's action names (FREE, PUNCH...) are messages 0x33b to 0x342, held at ACTION_TEXT. */
enum { ACTION_TEXT = 0x00350000u };
void sub_0006A3E0(void)
{
    const uint32_t id = arg(1u);
    ret(id >= 0x33bu && id <= 0x342u ? ACTION_TEXT + 0x40u * (id - 0x33bu) : 0x1234u);
}
void sub_000AA970(void) { ret(0x5555u); }
void sub_000AA9B0(void) { ret(0x6666u); }
void sub_00090AD0(void) { ret(0x0067a540u); }
void sub_000910A0(void) { ret(0x9900u + (arg(2u) & 0xffu)); } /* the game's text for that row */
void sub_00091370(void) { ret(3u); }
/* 0x91440 and 0x93270 ask for each row's text the way the game does; 0x91440
   draws each label right-aligned at x 0x1d4. */
void sub_00091440(void)
{
    const uint32_t page = arg(1u), cursor = arg(2u);
    const uint32_t count = hook(0x0011ac90u, &page, 1u);
    label_count = 0u;
    for (uint32_t row = 0u; row < count && row < 16u; ++row) {
        const uint32_t key[2] = {page, row};
        labels[label_count] = hook(0x000910a0u, key, 2u);
        snapshot(label_str[label_count], labels[label_count]);
        ++label_count;
        const uint32_t text[8] = {labels[row], 0x1d4u, 0x60u + 0x1au * row, 3u, 0x3f800000u, 0x3f800000u, 2u, 0x3f59999au};
        hook(0x000978e0u, text, 8u);
    }
    if (label_calls < 2u) {
        memcpy(label_lists[label_calls], labels, sizeof labels);
        label_list_counts[label_calls] = label_count;
        label_cursors[label_calls] = cursor;
    }
    ++label_calls;
    ret(0u);
}
void sub_00093270(void)
{
    const uint32_t page = arg(1u), table = arg(5u);
    const uint32_t count = hook(0x0011ac90u, &page, 1u);
    value_count = 0u;
    for (uint32_t row = 0u; row < count && row < 16u; ++row) {
        /* As 0x93270: (page, value row) gives a kind; (kind, choice) the text. */
        const uint32_t which[2] = {page, row};
        const uint32_t kind = hook(0x00091370u, which, 2u);
        const uint32_t key[2] = {kind, rd16(table + 2u * row)};
        values[value_count] = hook(0x000910a0u, key, 2u);
        snapshot(value_str[value_count], values[value_count]);
        ++value_count;
    }
    ret(0u);
}
/* Like 0x90b60: every layout record up to the end word gets animation state. */
static uint32_t layout_walked, cursor_visible = 99u, mark_cursors[2];
void sub_00090F00(void)
{
    mark_cursors[cursor_marks % 2u] = arg(4u);
    ++cursor_marks;
    cursor_visible = arg(6u);
    layout_walked = 0u;
    for (uint32_t record = arg(2u); rd32(record) != 0u && layout_walked < 64u; record += 28u, ++layout_walked)
        wr32(record + 0xcu, rd32(record + 0xcu) + 1u);
    ret(0u);
}
void recomp_d3d8_invalidate_textures(uint32_t base, uint32_t size) { (void)base; (void)size; ++invalidated; }

/* Button Config, as far as its rebinding hooks see it. */
static unsigned config_updates, config_leaves, config_sprites, config_lines, list_sprites, pad_type_seen;
typedef struct { uint32_t text, x, y; char s[40]; } Text;
static Text texts[128];
static unsigned text_count;
/* Sprites the rows queue themselves through 0xb1060: id, position, flips and tint. */
typedef struct { uint32_t id; int x, y; uint32_t flags, colour; } Queued;
static Queued queued[256];
static unsigned queued_count;
void sub_000B1060(void)
{
    const uint32_t d = arg(1u);
    if (queued_count < 256u)
        queued[queued_count++] = (Queued){rd32(d + 4u), (int16_t)rd16(d + 0xcu) / 16, (int16_t)rd16(d + 0xeu) / 16,
            rd32(d + 0x10u), rd32(d + 0x1cu)};
    ret(1u);
}
static unsigned queued_with(uint32_t id)
{
    unsigned n = 0u;
    for (unsigned i = 0u; i < queued_count; ++i) n += queued[i].id == id;
    return n;
}
/* A row's text: its action or label (centred on the bar), or what presses
   its button (on the keycap at its right); "" for none. */
static const char *row_text(unsigned row, bool centre)
{
    const uint32_t y = 0x4du + 0x22u * row + (centre ? 11u : 9u);
    for (unsigned i = 0u; i < text_count; ++i)
        if (texts[i].y == y && (centre ? texts[i].x == 488u : texts[i].x > 600u)) return texts[i].s;
    return "";
}
/* The index of the nth text drawn as s, or -1. */
static int text_index(const char *s, unsigned nth)
{
    for (unsigned i = 0u; i < text_count; ++i)
        if (strcmp(texts[i].s, s) == 0 && nth-- == 0u) return (int)i;
    return -1;
}
void sub_0011D480(void) { ++config_updates; ret(1u); }
void sub_0011B260(void) { ++config_leaves; ret(1u); }
void sub_0011AB90(void) { ret(0u); }
void sub_000FAB80(void) { ret(1u); }
void sub_00097C10(void) { ++list_sprites; ret(0u); }
void sub_000978E0(void)
{
    if (text_count < 128u) {
        texts[text_count] = (Text){arg(1u), arg(2u), arg(3u), ""};
        snapshot(texts[text_count++].s, arg(1u));
    }
    ret(0u);
}
static uint32_t last_sprite[7];
void sub_00097790(void)
{
    ++config_sprites;
    for (unsigned i = 0u; i < 7u; ++i) last_sprite[i] = arg(i + 1u);
    ret(0u);
}
void sub_000B1700(void) { ++config_lines; ret(0u); }
/* The left list: the plates page has the one chosen label; the device page
   has five rows when the pad type is not 4, Type A to D then Free Settings. */
void sub_000955E0(void)
{
    const uint32_t port = 0u;
    pad_type_seen = hook(0x000fab80u, &port, 1u);
    const uint32_t rows = rd16(PAGE) == 0x11u ? 1u : pad_type_seen == 4u ? 2u : 5u;
    for (uint32_t row = 0u; row < rows; ++row) {
        const uint32_t label[9] = {rd16(PAGE) == 0x11u ? 0x19a0004u : 0x19a0000u + row, 0x82u, 0x6du + 30u * row, 1u, 0u,
            0x3f800000u, 0x3f800000u, 0u, 0u};
        hook(0x00097c10u, label, 9u);
    }
    ret(0u);
}
/* The scene's draw: the list, then plates 0, 4, 5 and 6 (text, icon) and a line. */
void sub_00096720(void)
{
    static const uint32_t rows[4] = {0u, 4u, 5u, 6u};
    const uint32_t context = arg(1u);
    hook(0x000955e0u, &context, 1u);
    for (unsigned i = 0u; i < 4u; ++i) {
        const uint32_t row = rows[i];
        const uint32_t text[8] = {0x9999u, 0x252u, 0x58u + 0x22u * row, 3u, 0u, 0x3f800000u, 1u, 0x3f59999au};
        hook(0x000978e0u, text, 8u);
        const uint32_t icon[7] = {0x19a0009u + row, 500u, 0x4fu + 0x22u * row, 1u, 0u, 0x3f800000u, 0x3f800000u};
        hook(0x00097790u, icon, 7u);
    }
    const uint32_t line[2] = {0u, 0u};
    hook(0x000b1700u, line, 2u);
    /* The Duke's top, below its face. */
    const uint32_t picture[7] = {0x19a001au, 0x108u, 0x11cu, 4u, 0u, 0x3f800000u, 0x3f800000u};
    hook(0x00097790u, picture, 7u);
    ret(1u);
}
void recomp_stop(int code, const char *format, ...) { fprintf(stderr, "stop %d: %s\n", code, format); abort(); }

/* ---- The Jukebox, faked ----------------------------------------------------- */
static bool jb_requested;
static unsigned jb_opened, jb_closed, jb_choice[RECOMP_JUKEBOX_ROWS], jb_confirmed = 99u;
void recomp_jukebox_request_page(void) { jb_requested = true; }
bool recomp_jukebox_take_request(void) { const bool r = jb_requested; jb_requested = false; return r; }
void recomp_jukebox_page_opened(void) { ++jb_opened; }
void recomp_jukebox_page_closed(void) { ++jb_closed; }
const char *recomp_jukebox_label(unsigned row) { static const char *const l[6] = {"ALBUM", "TRACK", "PLAY MODE", "MUSIC SLOT", "SLOT PLAYS", "IMPORT DISC"}; return l[row]; }
unsigned recomp_jukebox_choices(unsigned row) { return row == 1u ? 46u : 3u; }
unsigned recomp_jukebox_choice(unsigned row) { return jb_choice[row]; }
void recomp_jukebox_choose(unsigned row, unsigned choice) { jb_choice[row] = choice; }
void recomp_jukebox_confirm(unsigned row) { jb_confirmed = row; }
static const char *jb_track = "Ayane";
const char *recomp_jukebox_value(unsigned row) { return row == 1u ? jb_track : "DOA4"; }
const char *recomp_jukebox_help(unsigned row) { (void)row; return "Help"; }

/* ---- Host ---------------------------------------------------------------------- */
static unsigned changed_setting = 99u, changed_choice = 99u, closed;
static unsigned rebinds;
static void host_changed(unsigned setting, unsigned choice, void *context) { (void)context; changed_setting = setting; changed_choice = choice; }
static void host_closed(void *context) { (void)context; ++closed; }
static const char *pad_names[4];
static const char *host_pad_name(unsigned port, void *context) { (void)context; return pad_names[port]; }
static unsigned listened = 99u, listened_device = 99u, reset_device = 99u;
static bool listening_now;
static const char *host_bound(unsigned binding, unsigned device)
{
    if (binding == RECOMP_INPUT_BIND_LTRIG) return "Backspace"; /* >15 chars with action: exercises NAME_CHARS = 32 */
    return binding == RECOMP_INPUT_BIND_A ? (device > 0u ? "LB" : "Space") : "W";
}
/* The screen name of a PlayStation pad, so the plates show it is label, not bound, that they draw. */
static const char *host_label(unsigned binding, unsigned device)
{
    return binding == RECOMP_INPUT_BIND_A && device != 0u ? "L1" : host_bound(binding, device);
}
static void host_listen(unsigned binding, unsigned device) { ++rebinds; listened = binding; listened_device = device; }
static bool host_listening(void) { return listening_now; }
static void host_reset(unsigned device) { reset_device = device; }
static const char *confirm_label_value = "Cross";
static const char *host_confirm_label(void) { return confirm_label_value; }

static const char *host_button_pad_name(unsigned port) { return pad_names[port]; }
static uint32_t kb_port;
static uint32_t host_keyboard_port(void) { return kb_port; }
static unsigned rebind_saves;
static void host_rebind_closed(void) { ++rebind_saves; }

static int fails;
static void expect(const char *what, int ok) { if (!ok) { fprintf(stderr, "FAIL pc settings: %s\n", what); ++fails; } }

static char ascii(uint32_t text)
{
    return (char)rd16(text);
}

/* A whole help line, as ASCII (other units become '?'). */
static char help_str[128];
static const char *help_line(uint32_t text)
{
    unsigned n = 0u;
    for (; n + 1u < sizeof help_str && rd16(text + 2u * n) != 0u; ++n) {
        const uint16_t unit = rd16(text + 2u * n);
        help_str[n] = unit < 0x80u ? (char)unit : '?';
    }
    help_str[n] = '\0';
    return help_str;
}

static void make_layout(void)
{
    /* Page 8's layout, which page 19 copies. */
    for (unsigned r = 0; r < 5u; ++r) {
        wr32(0x0067a540u + 28u * r, 0x5d010au + r);
        wr32(0x0067a540u + 28u * r + 0x14u, 0x40000u + (r == 4u));
        wr32(0x0067a540u + 28u * r + 0x18u, 0x883ec0u);
    }
    /* Page 4's: four rows, then rows 1 and 2's values. */
    for (unsigned r = 0; r < 6u; ++r) {
        const uint32_t at = r < 4u ? (0x5du + 26u * r) << 16 | 0x10au : (0x77u + 26u * (r - 4u)) << 16 | 0x1e0u;
        wr32(0x0067adf0u + 28u * r, at);
        wr32(0x0067adf0u + 28u * r + 4u, at);
        wr32(0x0067adf0u + 28u * r + 0x14u, 0x40000u + (r >= 4u));
    }
}

/* The pause menu's drawing, as QUICK SETTINGS asks for it. */
static int chosen_x;
static unsigned plates, chosen_plates, titles, title_width, descriptions, left_texts, centred_texts, right_texts;
static void quick_plate(int x, int y, int width, bool selected)
{
    (void)y; (void)width;
    ++plates;
    chosen_plates += selected;
    if (selected) chosen_x = x;
}
static void quick_title(int x, int y, int width, uint32_t text) { (void)x; (void)y; (void)text; ++titles; title_width = (unsigned)width; }
static int right_x_max;
static char quick_left[8][40], quick_right[8][40], quick_desc[128]; /* each draw's row labels, values and description */
static uint32_t right_text[8];
static void quick_text(uint32_t text, int x, int y, bool bright, unsigned align)
{
    (void)y; (void)bright;
    if (align == 2u) {
        if (right_texts < 8u) snapshot(quick_right[right_texts], text);
        right_text[right_texts++ % 8u] = text;
        if (x > right_x_max) right_x_max = x;
    } else if (align == 0u) {
        if (left_texts < 8u) snapshot(quick_left[left_texts], text);
        ++left_texts;
    } else {
        ++centred_texts;
    }
}
static void quick_description(uint32_t text)
{
    unsigned n = 0u;
    for (; n + 1u < sizeof quick_desc && rd16(text + 2u * n) != 0u; ++n) quick_desc[n] = (char)rd16(text + 2u * n);
    quick_desc[n] = '\0';
    ++descriptions;
}
static uint32_t quick_buttons_value, last_sound;
static unsigned sounds;
static uint32_t quick_buttons(void) { return quick_buttons_value; }
static void quick_sound(unsigned id) { last_sound = id; ++sounds; }
static void quick_press(uint32_t buttons)
{
    quick_buttons_value = buttons;
    recomp_pc_settings_quick_input();
    quick_buttons_value = 0u;
}

int main(void)
{
    recomp_runtime.registers.esp = STACK;
    make_layout();
    const uint8_t choices[RECOMP_PC_SETTING_COUNT] = {2, 5, 1, 0, 0, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1, 1, 1};
    RecompPcSettingsHost host = {host_changed, host_closed, NULL};
    host.pad_name = host_pad_name;
    const RecompButtonConfigHost rebind = {host_bound, host_label, host_listen, host_listening, host_reset, host_rebind_closed, host_button_pad_name, host_keyboard_port, host_confirm_label};
    recomp_runner_assets_reset();
    wr32(PROFILE_POINTER, PROFILE);
    /* Slot 0 plays Type A (A=F+P, White=P+K, Black=F+P+K, LT=NOT USED); slot 1 plays Type B (A=FREE). */
    static const char *const actions[8] = {"FREE", "PUNCH", "KICK", "F+P", "F+K", "P+K", "F+P+K", "NOT USED"};
    static const uint16_t type_a_codes[8] = {5, 0, 6, 7, 2, 1, 4, 3};
    static const uint16_t type_b_codes[8] = {5, 0, 6, 7, 4, 2, 3, 1};
    for (unsigned a = 0u; a < 8u; ++a) {
        wr16(0x00414ea0u + 2u * a, (uint16_t)(0x33bu + a));
        for (unsigned c = 0u; actions[a][c] != '\0'; ++c) wr16(ACTION_TEXT + 0x40u * a + 2u * c, (uint8_t)actions[a][c]);
        wr16(PROFILE + 0x1eu + 2u * a, type_a_codes[a]);
        wr16(PROFILE + 0x1eu + 0x14u + 2u * a, type_b_codes[a]);
    }
    *recomp_memory(PROFILE + 0x1au, 1u) = 80u;
    *recomp_memory(PROFILE + 0x1bu, 1u) = 70u;
    *recomp_memory(PROFILE + 0x1cu, 1u) = 100u;
    recomp_pc_settings_install(&host, choices);
    recomp_button_config_install(&rebind);
    /* The layout: Display's 6 row records, 6 value records, then the end word. */
    uint32_t page = 19u;
    const uint32_t layout = hook(0x00090ad0u, &page, 1u);
    expect("layout rows", rd32(layout) == (0x5du << 16 | 0x10au) && rd32(layout + 5u * 28u) == ((0x5du + 130u) << 16 | 0x10au));
    expect("layout values", rd32(layout + 6u * 28u) == (0x5du << 16 | 0x1e0u) &&
        rd32(layout + 6u * 28u + 0x14u) == 0x40001u && rd32(layout + 11u * 28u + 0x18u) == 0x883ec0u);
    expect("layout end", rd32(layout + 12u * 28u) == 0u && layout >= XBOX_RUNNER_ASSET_BASE &&
        layout + 12u * 28u + 4u <= XBOX_RUNNER_ASSET_BASE + XBOX_RUNNER_ASSET_SIZE);
    expect("page tables", rd32(0x0067af50u + 4u * 19u) != 0u && rd32(0x0067aff0u + 4u * 19u) != 0u &&
        rd32(0x0067afa0u + 4u * 19u) != 0u && rd32(0x0067af00u + 4u * 19u) != 0u &&
        rd32(0x0067b040u + 4u * 19u) != 0u);
    expect("choices kept", recomp_pc_settings_choice(RECOMP_PC_SCREEN) == 4u &&
        recomp_pc_settings_choice(RECOMP_PC_INTRO) == 1u && recomp_pc_settings_choice(RECOMP_PC_SHARPEN) == 0u &&
        recomp_pc_settings_choice(RECOMP_PC_AO) == 0u);
    expect("choice counts", recomp_pc_settings_choices(RECOMP_PC_MSAA) == 4u &&
        recomp_pc_settings_choices(RECOMP_PC_SHARPEN) == 4u && recomp_pc_settings_choices(RECOMP_PC_AO) == 2u &&
        recomp_pc_settings_choices(RECOMP_PC_LIGHTING) == 2u &&
        recomp_pc_settings_choices(RECOMP_PC_RENDERER) == 3u && recomp_pc_settings_choices(RECOMP_PC_DISPLAY_MODE) == 3u &&
        recomp_pc_settings_choices(RECOMP_PC_MUSIC_VOLUME) == 101u &&
        recomp_pc_settings_choices(RECOMP_PC_EFFECTS_VOLUME) == 101u &&
        recomp_pc_settings_choices(RECOMP_PC_VOICE_VOLUME) == 101u &&
        recomp_pc_settings_choices(RECOMP_PC_NETPLAY_STATS) == 2u &&
        recomp_pc_settings_choices(RECOMP_PC_FRAME_DATA) == 3u &&
        recomp_pc_settings_choices(RECOMP_PC_HOLD_FEEDBACK) == 3u &&
        recomp_pc_settings_choices(RECOMP_PC_JUKEBOX_TOAST) == 2u &&
        recomp_pc_settings_choices(RECOMP_PC_NETPLAY_DELAY) == 10u &&
        recomp_pc_settings_choices(RECOMP_PC_REMEMBER_PICKS) == 2u &&
        recomp_pc_settings_choices(RECOMP_PC_KEYBOARD_PORT) == 4u &&
        recomp_pc_settings_choices(RECOMP_PC_FPS) == 4u && recomp_pc_settings_choices(RECOMP_PC_VOICE_CHAT) == 3u &&
        recomp_pc_settings_choices(99u) == 0u);
    expect("live rows", recomp_pc_settings_applies_now(RECOMP_PC_UNLOCKS) &&
        recomp_pc_settings_applies_now(RECOMP_PC_FREE_CAMERA) &&
        recomp_pc_settings_applies_now(RECOMP_PC_DEDICATION) && recomp_pc_settings_applies_now(RECOMP_PC_FIGHT_HUD) &&
        recomp_pc_settings_applies_now(RECOMP_PC_MUSIC_VOLUME) && recomp_pc_settings_applies_now(RECOMP_PC_VOICE_VOLUME) &&
        recomp_pc_settings_applies_now(RECOMP_PC_JUKEBOX_TOAST) &&
        recomp_pc_settings_applies_now(RECOMP_PC_REMEMBER_PICKS) &&
        recomp_pc_settings_applies_now(RECOMP_PC_HOLD_FEEDBACK) &&
        recomp_pc_settings_applies_now(RECOMP_PC_NETPLAY_STATS) && recomp_pc_settings_applies_now(RECOMP_PC_NETPLAY_DELAY) &&
        recomp_pc_settings_applies_now(RECOMP_PC_LIGHTING) &&
        recomp_pc_settings_applies_now(RECOMP_PC_FPS) && recomp_pc_settings_applies_now(RECOMP_PC_VOICE_CHAT) &&
        !recomp_pc_settings_applies_now(RECOMP_PC_SCREEN) &&
        !recomp_pc_settings_applies_now(RECOMP_PC_SHARPEN) && !recomp_pc_settings_applies_now(RECOMP_PC_AO) &&
        !recomp_pc_settings_applies_now(RECOMP_PC_MSAA));
    recomp_pc_settings_set_live(RECOMP_PC_MSAA, true);
    recomp_pc_settings_set_live(RECOMP_PC_SHARPEN, true);
    recomp_pc_settings_set_live(RECOMP_PC_AO, true);
    recomp_pc_settings_set_live(RECOMP_PC_FREE_CAMERA, false); /* as online */
    expect("renderer rows", recomp_pc_settings_applies_now(RECOMP_PC_MSAA) &&
        recomp_pc_settings_applies_now(RECOMP_PC_SHARPEN) && recomp_pc_settings_applies_now(RECOMP_PC_AO) &&
        !recomp_pc_settings_applies_now(RECOMP_PC_FREE_CAMERA) && recomp_pc_settings_applies_now(RECOMP_PC_UNLOCKS));

    /* Row counts: the top list is the game's, page 19 Display's six settings, others the game's. */
    page = 0u;
    expect("top rows", hook(0x0011ac90u, &page, 1u) == 4u && hook(0x0011ad10u, &page, 1u) == 4u);
    page = 19u;
    expect("pc rows", hook(0x0011ac90u, &page, 1u) == 6u);
    page = 8u;
    expect("game rows", hook(0x0011ac90u, &page, 1u) == 4u);

    /* The top list is the game's: seven rows and a glow, its input and help untouched. */
    wr16(DEPTH, 0u); wr16(PAGE, 0u); wr16(CURSORS, 5u);
    const uint32_t context = 0x00300000u;
    drawn_count = 0u;
    hook(0x00095a70u, &context, 1u);
    expect("game top list", drawn_count == 8u && drawn[6].id == 0x3000du + 5u && drawn[6].y == 0x5du + 5u * 26u);
    expect("sprite rect", recomp_runner_assets_lookup_manual(0x000aa970u) != NULL &&
        recomp_pc_settings_lookup_manual(0x000aa970u) == NULL && recomp_pc_settings_lookup_manual(0x0006a3e0u) == NULL);
    expect("no top-list hooks", recomp_pc_settings_lookup_manual(0x000976f0u) == NULL &&
        recomp_pc_settings_lookup_manual(0x00095a10u) == NULL);
    const uint32_t top_help[3] = {0u, 5u, 0u};
    hook(0x00091560u, top_help, 3u);
    expect("game help", help_page == 0u && help_cursor == 5u && help_text == 0x1234u);
    uint32_t none[2] = {0u, 0u};
    hook(0x0011cfc0u, none, 2u);
    expect("game top input", original_update == 1u);
    /* Texts other modules add through runner_assets: per language, past PC Settings' own. */
    static const recomp_utf16 quit_english[] = u"Quit", quit_french_text[] = u"Quitter";
    const recomp_utf16 *const quit_texts[6] = {quit_english, quit_english, quit_french_text,
        quit_english, quit_english, quit_english};
    recomp_runner_text_set(RECOMP_RUNNER_TEXT_QUIT, quit_texts);
    const uint32_t quit_french[2] = {RECOMP_RUNNER_TEXT_QUIT, 2u}, quit_unknown[2] = {RECOMP_RUNNER_TEXT_QUIT + 1u, 2u};
    const uint32_t french = hook(0x0006a3e0u, quit_french, 2u);
    expect("runner texts", ascii(french) == 'Q' && rd16(french + 8u) == 't' &&
        hook(0x0006a3e0u, quit_unknown, 2u) == 0x1234u);

    /* The main menu's PC SETTINGS: the next update opens page 19 alone, on its categories. */
    recomp_pc_settings_request_page();
    hook(0x0011cfc0u, none, 2u);
    expect("pc opens", rd16(DEPTH) == 1u && rd16(PAGE) == 19u && rd16(CURSORS + 2u) == 0u && original_update == 1u);
    drawn_count = 0u;
    hook(0x00095a70u, &context, 1u);
    expect("no top list beside it", drawn_count == 0u);
    const uint32_t category_help[3] = {19u, 0u, 0u};
    hook(0x00091560u, category_help, 3u);
    expect("category help", help_page == 0u && help_cursor == 0u && ascii(help_text) == 'D'); /* "Display mode, ..." */

    /* Page 19's draw: the category list, then Display's settings, without a cursor. */
    wr32(context + 0x10u, 0x3f800000u);
    const uint32_t draw = rd32(0x0067aff0u + 4u * 19u);
    label_calls = 0u; cursor_marks = 0u; text_count = 0u;
    hook(draw, &context, 1u);
    expect("categories", label_calls == 2u && label_list_counts[0] == 6u && ascii(label_lists[0][0]) == 'D' &&
        ascii(label_lists[0][1]) == 'G' && ascii(label_lists[0][4]) == 'H' && ascii(label_lists[0][5]) == 'C' &&
        label_cursors[0] == 0u && mark_cursors[0] == 0u);
    expect("categories drawn left", text_count == 12u && texts[0].x == 0x1d4u - 0x10au + 0x24u &&
        texts[5].x == texts[0].x && texts[6].x == 0x1d4u);
    expect("display settings", label_list_counts[1] == 6u && ascii(label_lists[1][0]) == 'D' &&
        ascii(label_lists[1][1]) == 'R' && ascii(label_lists[1][5]) == 'F' &&
        label_cursors[1] == 0xffffu && mark_cursors[1] == 0xffffu);
    expect("display values", value_count == 6u && ascii(values[0]) == 'B' && ascii(values[1]) == '1' &&
        ascii(values[5]) == '6'); /* Borderless, 1080p, 60 fps */
    expect("cursor marks", cursor_marks == 2u && layout_walked == 12u && cursor_visible == 1u);
    const uint32_t category_layout_page = 19u;
    expect("labels only while drawing", hook(0x000910a0u, (uint32_t[2]){19u, 0u}, 2u) == 0x9900u &&
        hook(0x00090ad0u, &category_layout_page, 1u) == layout);

    /* Down to Graphics shows its five settings; right goes into them. */
    nav_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    label_calls = 0u;
    hook(draw, &context, 1u);
    expect("graphics", rd16(CURSORS + 2u) == 1u && label_cursors[0] == 1u && label_list_counts[1] == 5u &&
        ascii(label_lists[1][0]) == 'M' && ascii(label_lists[1][4]) == 'L' && changed_setting == 99u);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    label_calls = 0u; cursor_marks = 0u;
    hook(draw, &context, 1u);
    expect("into the settings", rd16(CURSORS + 2u) == 0u && label_cursors[0] == 1u && mark_cursors[0] == 0xffffu &&
        label_cursors[1] == 0u && mark_cursors[1] == 0u && changed_setting == 99u);
    const uint32_t msaa_help[3] = {19u, 0u, 0u}, smaa_help[3] = {19u, 1u, 0u}, sharpen_help[3] = {19u, 2u, 0u},
        lighting_help[3] = {19u, 4u, 0u};
    /* A setting's help says what it does; a live one adds nothing about timing. */
    hook(0x00091560u, msaa_help, 3u);
    expect("live help", help_page == 0u && help_cursor == 0u &&
        strcmp(help_line(help_text), "Multisample anti-aliasing: smooths jagged 3D edges.") == 0);
    hook(0x00091560u, lighting_help, 3u);
    expect("lighting live help", strcmp(help_line(help_text),
        "Per-pixel smooths lighting; Original uses vertex lighting.") == 0);
    hook(0x00091560u, smaa_help, 3u);
    expect("next launch help", strcmp(help_line(help_text),
        "SMAA post-process anti-aliasing: smooths edges cheaply. (Next launch)") == 0);
    wr16(CURSORS + 2u, 2u); step_delta = 1; /* the Sharpening row */
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("sharpen change", changed_setting == RECOMP_PC_SHARPEN && changed_choice == 1u &&
        recomp_pc_settings_choice(RECOMP_PC_SHARPEN) == 1u);
    hook(0x00091560u, sharpen_help, 3u);
    expect("sharpen help", strcmp(help_line(help_text), "FidelityFX CAS sharpening applied after anti-aliasing.") == 0);
    hook(draw, &context, 1u);
    expect("values", value_count == 5u && ascii(values[2]) == 'L' && ascii(values[4]) == 'O'); /* Low, Original */
    /* Back returns to the categories, on Graphics; confirm goes in again. */
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    expect("back to categories", rd16(CURSORS + 2u) == 1u && closed == 0u && rd16(DEPTH) == 1u);
    nav_delta = 1;
    hook(0x0011cfc0u, none, 2u); /* Audio */
    hook(0x0011cfc0u, none, 2u); /* Gameplay */
    nav_delta = 0;
    confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    confirm_pressed = 0u;
    const uint32_t free_help[3] = {19u, 2u, 0u};
    hook(0x00091560u, free_help, 3u);
    expect("online run next start", rd16(CURSORS + 2u) == 0u && strcmp(help_line(help_text),
        "Press F1 or R3 to fly the camera and take screenshots. (Next launch)") == 0); /* Free Camera, off as online */
    recomp_pc_settings_set_after_online(RECOMP_PC_FREE_CAMERA, true); /* as Live logged on */
    hook(0x00091560u, free_help, 3u);
    expect("leave online help", strcmp(help_line(help_text),
        "Press F1 or R3 to fly the camera and take screenshots. (After DOA ONLINE)") == 0);
    const uint32_t dedication_help[3] = {19u, 5u, 0u}, picks_help[3] = {19u, 6u, 0u};
    hook(0x00091560u, dedication_help, 3u);
    expect("dedication help", strcmp(help_line(help_text), "Tomonobu Itagaki memorial card before Story Mode credits.") == 0);
    hook(0x00091560u, picks_help, 3u);
    expect("remember picks help", strcmp(help_line(help_text), "Remembers your last fighter and stage selections.") == 0);
    recomp_pc_settings_set_after_online(RECOMP_PC_FREE_CAMERA, false);
    /* Gameplay holds seven rows; Remember Picks is the seventh and starts Off. */
    label_calls = 0u;
    hook(draw, &context, 1u);
    expect("gameplay rows", label_list_counts[1] == 7u && value_count == 7u &&
        strcmp(label_str[6], "Remember Picks") == 0 && strcmp(value_str[6], "Off") == 0);
    wr16(CURSORS + 2u, 6u);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("remember picks row", changed_setting == RECOMP_PC_REMEMBER_PICKS && changed_choice == 1u &&
        recomp_pc_settings_choice(RECOMP_PC_REMEMBER_PICKS) == 1u);
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;

    /* Audio: the output, the game's own Music, S.E. and Voice volumes, read
       from its profile, hit voices and the Jukebox toast. Right steps Music at once. */
    nav_delta = -1;
    hook(0x0011cfc0u, none, 2u); /* up to Audio */
    nav_delta = 0;
    confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    confirm_pressed = 0u;
    hook(draw, &context, 1u);
    expect("audio values", value_count == 7u && ascii(values[0]) == 'S' &&
        ascii(values[1]) == '8' && rd16(values[1] + 2u) == '0' && ascii(values[2]) == '7' &&
        ascii(values[3]) == '1' && rd16(values[3] + 4u) == '0' && ascii(values[4]) == 'Q' &&
        ascii(values[5]) == 'O' && rd16(values[5] + 2u) == 'f'); /* the Jukebox toast row: Off, as saved */
    nav_delta = 1; step_delta = 1; /* down to Music, then right */
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0; step_delta = 0;
    expect("music volume change", changed_setting == RECOMP_PC_MUSIC_VOLUME && changed_choice == 81u &&
        *recomp_memory(PROFILE + 0x1au, 1u) == 81u && volume_set[0] == 81u && volume_set[1] == 999u);
    *recomp_memory(PROFILE + 0x1bu, 1u) = 42u; /* the game's own page moved S.E. */
    hook(draw, &context, 1u);
    expect("volumes follow the game", ascii(values[1]) == '8' && rd16(values[1] + 2u) == '1' &&
        ascii(values[2]) == '4' && rd16(values[2] + 2u) == '2');
    changed_setting = 99u;
    nav_delta = 2; step_delta = 1; /* down to Voice, already at 100 */
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0; step_delta = 0;
    expect("volume stops at 100", changed_setting == 99u && *recomp_memory(PROFILE + 0x1cu, 1u) == 100u &&
        volume_set[2] == 999u);
    /* Voice Chat, the seventh row, starts Muted and steps On, Off, then Muted again. */
    expect("voice chat row", strcmp(label_str[6], "Voice Chat") == 0 && strcmp(value_str[6], "Muted") == 0);
    const uint32_t voice_chat_help[3] = {19u, 6u, 0u};
    hook(0x00091560u, voice_chat_help, 3u);
    expect("voice chat help", strcmp(help_line(help_text),
        "Muted starts your mic muted; press F7 to mute or unmute.") == 0);
    wr16(CURSORS + 2u, 6u);
    static const char *const voice_chats[3] = {"On", "Off", "Muted"};
    for (unsigned step = 0u; step < 3u; ++step) {
        step_delta = 1;
        hook(0x0011cfc0u, none, 2u);
        step_delta = 0;
        hook(draw, &context, 1u);
        expect("voice chat steps", changed_setting == RECOMP_PC_VOICE_CHAT && changed_choice == (step + 1u) % 3u &&
            recomp_pc_settings_choice(RECOMP_PC_VOICE_CHAT) == (step + 1u) % 3u &&
            strcmp(value_str[6], voice_chats[step]) == 0);
    }
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u); /* back to the categories, on Audio */
    back_pressed = 0u;
    nav_delta = 1;
    hook(0x0011cfc0u, none, 2u); /* and down to Gameplay again */
    nav_delta = 0;

    /* German: categories, settings and the last setting's values. */
    language = 3u;
    nav_delta = -3; /* up to Display */
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    label_calls = 0u;
    hook(draw, &context, 1u);
    expect("german", ascii(label_lists[0][0]) == 'A' && ascii(label_lists[1][0]) == 'A' && rd16(label_lists[1][1] + 8u) == 0xf6u &&
        ascii(values[0]) == 'R'); /* Anzeige, Anzeigemodus, Aufl\u00f6sung, Rahmenlos */
    language = 1u;
    /* Controllers: a read-only row for each player's port. */
    pad_names[1] = "Xbox Wireless Controller";
    pad_names[2] = "";
    nav_delta = -1; /* wraps to Controllers */
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    label_calls = 0u;
    hook(draw, &context, 1u);
    expect("controller rows", rd16(CURSORS + 2u) == 5u && label_list_counts[1] == 6u && value_count == 6u &&
        strcmp(label_str[0], "P1") == 0 && strcmp(label_str[3], "P4") == 0 &&
        strcmp(label_str[4], "Keyboard") == 0 && strcmp(label_str[5], "Rebind") == 0);
    expect("controller names", strcmp(value_str[0], "Keyboard") == 0 && strcmp(value_str[1], "Xbox Wireless Controller") == 0 &&
        strcmp(value_str[2], "Controller") == 0 && strcmp(value_str[3], "None") == 0 &&
        strcmp(value_str[4], "P1") == 0 && strcmp(value_str[5], "") == 0);
    expect("controller text is host-only", rd16(labels[0]) == 0u && rd16(values[1]) == 0u);
    pad_names[0] = "PS5 Controller"; /* plugged in */
    pad_names[1] = NULL;             /* removed */
    pad_names[3] = "DualSense Wireless Controller\xc3\xa9";
    hook(draw, &context, 1u);
    expect("controller rows follow the pads", strcmp(value_str[0], "PS5 Controller") == 0 &&
        strcmp(value_str[1], "None") == 0 && strcmp(value_str[3], "DualSense Wireless...") == 0);
    /* The rows only show: stepping one changes no setting, and its help is the category's. */
    changed_setting = 99u;
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u); /* into the rows */
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    hook(0x00091560u, free_help, 3u);
    expect("controller rows do not change", rd16(CURSORS + 2u) == 0u && changed_setting == 99u &&
        strcmp(help_line(help_text), "Shows the controller or keyboard assigned to this player port.") == 0);
    /* Row 4 (Keyboard) steps the keyboard player port live; row 5 (Rebind) opens Button Config and returns to PC Settings. */
    nav_delta = 4;
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("keyboard port steps live", rd16(CURSORS + 2u) == 4u &&
        changed_setting == RECOMP_PC_KEYBOARD_PORT && changed_choice == 1u);
    hook(draw, &context, 1u);
    expect("keyboard label follows port", strcmp(value_str[1], "Keyboard") == 0 && strcmp(value_str[4], "P2") == 0);
    step_delta = -1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    nav_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    confirm_pressed = 0u;
    expect("pc settings rebind opens button config", rd16(PAGE) == 0x10u && rd16(DEPTH) == 3u);
    hook(0x0011b260u, none, 0u);
    expect("pc settings rebind returns to pc settings", rd16(PAGE) == 19u && rd16(DEPTH) == 1u &&
        rebind_saves == 1u && config_leaves == 1u);
    rebind_saves = config_leaves = 0u;
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    /* HUD holds the last rows. */
    nav_delta = -1; /* wraps to HUD */
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0;
    label_calls = 0u;
    hook(draw, &context, 1u);
    expect("hud", rd16(CURSORS + 2u) == 4u && label_list_counts[1] == 6u && ascii(label_lists[1][0]) == 'L' &&
        ascii(label_lists[1][1]) == 'F' && ascii(label_lists[1][2]) == 'N' && ascii(label_lists[1][3]) == 'F' &&
        ascii(label_lists[1][4]) == 'H' && ascii(label_lists[1][5]) == 'I' && ascii(values[1]) == 'D' &&
        ascii(values[4]) == 'O' && ascii(values[5]) == 'A' &&
        layout_walked == 12u); /* Life Bar, Fight HUD Damage, Netplay Stats, Frame Data, Hold Feedback Off, Input Delay Auto */
    /* Into HUD's rows: Netplay Stats steps from Off to On and the host hears it. */
    confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    confirm_pressed = 0u;
    /* Life Bar's help tells its colours; on Custom (left from Default wraps there) it tells where to set one. */
    const uint32_t life_help[3] = {19u, 0u, 0u};
    hook(0x00091560u, life_help, 3u);
    expect("life bar help", strcmp(help_line(help_text), "Life bar colour; red bars switch damage drain to gold.") == 0);
    step_delta = -1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    hook(0x00091560u, life_help, 3u);
    expect("life bar custom help", recomp_pc_settings_choice(RECOMP_PC_LIFE_BAR) == 17u &&
        strcmp(help_line(help_text), "Set lifeBarCustom hex RGB in launcher.json for a custom colour.") == 0);
    language = 3u;
    hook(0x00091560u, life_help, 3u);
    expect("german custom help", strcmp(help_line(help_text), "Eigene Farbe: lifeBarCustom (Hex-RGB) in launcher.json.") == 0);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    hook(0x00091560u, life_help, 3u);
    expect("german help", strcmp(help_line(help_text), "Farbe der Leiste; bei Rot wird der Schadensverlauf golden.") == 0);
    language = 1u;
    wr16(CURSORS + 2u, 2u);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("netplay stats row", changed_setting == RECOMP_PC_NETPLAY_STATS && changed_choice == 1u &&
        recomp_pc_settings_choice(RECOMP_PC_NETPLAY_STATS) == 1u);
    /* and Frame Data, the row under it, the same way. */
    wr16(CURSORS + 2u, 3u);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("frame data row", changed_setting == RECOMP_PC_FRAME_DATA && changed_choice == 1u &&
        recomp_pc_settings_choice(RECOMP_PC_FRAME_DATA) == 1u);
    /* Frame Data and Hold Feedback step through Off, Sparring and Always. */
    hook(draw, &context, 1u);
    expect("frame data sparring", strcmp(value_str[3], "Sparring") == 0);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    hook(draw, &context, 1u);
    expect("frame data always", recomp_pc_settings_choice(RECOMP_PC_FRAME_DATA) == RECOMP_PC_HUD_ALWAYS &&
        strcmp(value_str[3], "Always") == 0);
    hook(0x0011cfc0u, none, 2u);
    hook(draw, &context, 1u);
    expect("frame data wraps off", recomp_pc_settings_choice(RECOMP_PC_FRAME_DATA) == RECOMP_PC_HUD_OFF &&
        strcmp(value_str[3], "Off") == 0);
    hook(0x0011cfc0u, none, 2u); /* back to Sparring */
    wr16(CURSORS + 2u, 4u);
    hook(0x0011cfc0u, none, 2u);
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    hook(draw, &context, 1u);
    expect("hold feedback always", recomp_pc_settings_choice(RECOMP_PC_HOLD_FEEDBACK) == RECOMP_PC_HUD_ALWAYS &&
        strcmp(value_str[4], "Always") == 0 && changed_setting == RECOMP_PC_HOLD_FEEDBACK);
    const uint32_t frame_help[3] = {19u, 3u, 0u}, hold_help[3] = {19u, 4u, 0u};
    hook(0x00091560u, frame_help, 3u);
    expect("frame data help", strcmp(help_line(help_text), "Move frames and advantage in Sparring or online rollback.") == 0);
    hook(0x00091560u, hold_help, 3u);
    expect("hold feedback help", strcmp(help_line(help_text), "Judges hold timing and height in Sparring or online.") == 0);
    /* and Input Delay, the last row, from Auto to 0 F. */
    wr16(CURSORS + 2u, 5u);
    step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    step_delta = 0;
    expect("input delay row", changed_setting == RECOMP_PC_NETPLAY_DELAY && changed_choice == 1u &&
        recomp_pc_settings_choice(RECOMP_PC_NETPLAY_DELAY) == 1u);
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    expect("back to the hud categories", rd16(CURSORS + 2u) == 4u);
    expect("leave draw", rd32(0x0067afa0u + 4u * 19u) != draw);
    hook(rd32(0x0067af50u + 4u * 19u), &context, 1u);
    expect("enter resets", rd32(layout + 0xcu) == 0u && rd32(layout + 12u * 28u) == 0u); /* HUD's 6 rows and values, then the end */

    /* Back on the categories leaves Options for the main menu and saves. */
    const unsigned pc_left_before = left_options;
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    expect("pc close", closed == 1u && left_options == pc_left_before + 1u && rd16(DEPTH) == 0u && rd16(PAGE) == 0u);
    /* While Options fades out the top list neither draws nor takes input. */
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    expect("no options list while leaving", left_options == pc_left_before + 1u && original_update == 1u);
    hook(0x0011afd0u, none, 0u);
    expect("options init clears page 19", options_inits == 1u);

    /* The Controller page (4): Rebind is row 3, before Default. */
    language = 1u;
    page = 4u;
    expect("controller rows", hook(0x0011ac90u, &page, 1u) == 5u && hook(0x0011ad10u, &page, 1u) == 5u);
    const uint32_t controller = hook(0x00090ad0u, &page, 1u);
    expect("controller layout", controller != 0x0067adf0u &&
        rd32(controller + 3u * 28u) == (0xabu << 16 | 0x10au) && rd32(controller + 4u * 28u) == (0xc5u << 16 | 0x10au) &&
        rd32(controller + 4u * 28u + 4u) == (0xc5u << 16 | 0x10au) && rd32(controller + 5u * 28u) == (0x77u << 16 | 0x1e0u) &&
        rd32(controller + 6u * 28u + 0x14u) == 0x40001u && rd32(controller + 7u * 28u) == 0u);
    /* The page's draw passes the game's layout to the cursor by address. */
    const uint32_t mark[6] = {context, 0x0067adf0u, 6u, 3u, 5u, 1u};
    hook(0x00090f00u, mark, 6u);
    expect("controller cursor", layout_walked == 7u && rd32(controller + 6u * 28u + 0xcu) == 1u);
    hook(0x00091ca0u, NULL, 0u);
    expect("controller reset", rd32(controller + 0xcu) == 0u && rd32(controller + 6u * 28u + 0xcu) == 0u);
    const uint32_t controller_labels[4] = {4u, 3u, 0x3f800000u, 0u};
    hook(0x00091440u, controller_labels, 4u);
    expect("controller labels", label_count == 5u && labels[2] == 0x9902u && ascii(labels[3]) == 'R' &&
        rd16(labels[3] + 2u) == 'e' && labels[4] == 0x9903u);
    const uint32_t default_key[2] = {4u, 3u};
    expect("controller labels only while drawing", hook(0x000910a0u, default_key, 2u) == 0x9903u);
    const uint32_t rebind_help[3] = {4u, 3u, 0u}, default_help[3] = {4u, 4u, 0u}, vibration_help[3] = {4u, 1u, 0u};
    hook(0x00091560u, rebind_help, 3u);
    expect("rebind help", help_page == 0u && help_cursor == 0u && ascii(help_text) == 'C'); /* "Change ..." */
    hook(0x00091560u, default_help, 3u);
    expect("default help", help_page == 4u && help_cursor == 3u && help_text == 0x1234u);
    hook(0x00091560u, vibration_help, 3u);
    expect("vibration help", help_cursor == 1u && help_text == 0x1234u);
    /* A on Rebind opens Button Config on its device list; the game's handler keeps the other rows. */
    const unsigned updates = original_update;
    wr16(DEPTH, 1u); wr16(PAGE, 4u); wr16(CURSORS + 2u, 3u); confirm_pressed = 1u;
    expect("rebind opens", hook(0x0011cfc0u, none, 2u) == 1u && scene == 0x19u && rd16(DEPTH) == 3u &&
        rd16(PAGE) == 0x10u && rd16(CURSORS + 6u) == 0u && original_update == updates);
    scene = 0u;
    wr16(DEPTH, 1u); wr16(PAGE, 4u);
    wr16(CURSORS + 2u, 2u);
    hook(0x0011cfc0u, none, 2u);
    wr16(CURSORS + 2u, 3u); confirm_pressed = 0u;
    hook(0x0011cfc0u, none, 2u);
    expect("game rows", scene == 0u && original_update == updates + 2u);

    /* Button Config's device list: the keyboard, All Controllers, then each connected pad. */
    const uint32_t config = 0x00260000u;
    wr16(DEPTH, 3u); wr16(PAGE, 0x10u); nav_delta = 1;
    hook(0x0011d480u, &config, 1u);
    expect("device pick", config_updates == 0u && rd16(CURSORS + 6u) == 1u);
    nav_delta = 0; text_count = 0u; queued_count = 0u;
    hook(0x00096720u, &config, 1u);
    /* Each connected pad by name (port 1 has none; a pad whose name has no letter is Controller). */
    expect("device list", pad_type_seen == 0u && list_sprites == 0u && text_count > 5u &&
        strcmp(texts[0].s, "Keyboard") == 0 && strcmp(texts[1].s, "All Controllers") == 0 &&
        strcmp(texts[2].s, "PS5 Controller") == 0 && strcmp(texts[3].s, "Controller") == 0 &&
        strcmp(texts[4].s, "DualSense Wireless...") == 0 && texts[1].y > texts[0].y && texts[4].y > texts[3].y);
    expect("device names are host-only", rd16(texts[2].text) == 0u && rd16(texts[4].text) == 0u);
    /* The device page previews the list's top nine rows, the game's plates, icons and line dropped:
       each row's action, its bubbles, and what presses it on a keycap - host_label's "L1", not "LB",
       White/Black at the profile's entries 2/3, and a label as long as Backspace. */
    expect("row actions", strcmp(row_text(0u, true), "F+P") == 0 && strcmp(row_text(4u, true), "P+K") == 0 &&
        strcmp(row_text(5u, true), "F+P+K") == 0 && strcmp(row_text(6u, true), "NOT USED") == 0 &&
        strcmp(row_text(8u, true), "Up") == 0 && config_sprites == 1u && config_lines == 0u);
    /* The pad picture moves under the device list at 0.55 of its size. */
    expect("picture", last_sprite[0] == 0x19a001au && last_sprite[1] == 97u && last_sprite[2] == 361u &&
        last_sprite[5] == 0x3f0ccccdu && last_sprite[6] == 0x3f0ccccdu);
    expect("row presses", strcmp(row_text(0u, false), "L1") == 0 && strcmp(row_text(4u, false), "W") == 0 &&
        strcmp(row_text(6u, false), "Backspace") == 0 && strcmp(row_text(8u, false), "W") == 0);
    /* F+P, K, F, P, P+K, F+P+K, nothing, F+K: twelve bubbles and five plus signs; an arrow for Up;
       nine plates of six pieces, no dots off the plates page; the scroll bar's track and thumb. */
    expect("row art", queued_with(recomp_rebind_art_sprite(REBIND_ART_BUBBLE)) == 12u &&
        text_index("+", 4u) >= 0 && text_index("+", 5u) < 0 &&
        queued_with(recomp_rebind_art_sprite(REBIND_ART_ARROW_UP)) == 1u &&
        queued_with(recomp_rebind_art_sprite(REBIND_ART_PLATE_BAR)) == 9u &&
        queued_with(recomp_rebind_art_sprite(REBIND_ART_PLATE_CAP)) == 18u && queued_with(0x019a0007u) == 0u &&
        queued_with(0x019a0008u) == 0u && queued_with(recomp_rebind_art_sprite(REBIND_ART_BAR_MIDDLE)) == 2u);
    /* An out-of-range profile code falls back to NOT USED (not F+P+K). */
    wr16(PROFILE + 0x1eu + 2u * 7u, 99u);
    text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("invalid code is not used", strcmp(row_text(0u, true), "NOT USED") == 0);
    wr16(PROFILE + 0x1eu + 2u * 7u, 3u);
    /* Keyboard reads its configured player port's slot (here slot 1 = Type B) even while active menu slot is 0,
       below its menu keys. */
    kb_port = 1u; wr16(CURSORS + 6u, 0u); text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("keyboard menu keys", strcmp(row_text(0u, true), "Confirm") == 0 && strcmp(row_text(1u, true), "Cancel") == 0);
    expect("keyboard uses keyboard port", strcmp(row_text(2u, true), "FREE") == 0 &&
        strcmp(row_text(2u, false), "Space") == 0);
    kb_port = 0u; wr16(CURSORS + 6u, 1u);
    /* All Controllers opens the shared set's plates; its buttons listen and reset as a device of their own. */
    confirm_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    expect("all plates", rd16(DEPTH) == 4u && rd16(PAGE) == 0x11u);
    /* Plate help uses confirm_label ("Cross"), not host_label's rebound "L1", and
       falls back to plain "A" when confirm_label returns NULL or is unset. */
    const uint32_t plate_help[3] = {0x11u, 0u, 0u};
    hook(0x00091560u, plate_help, 3u);
    expect("plate help keeps menu confirm label", ascii(help_text) == 'C' && rd16(help_text + 2u) == 'r');
    confirm_label_value = NULL;
    hook(0x00091560u, plate_help, 3u);
    expect("plate help falls back to A when confirm_label returns NULL", ascii(help_text) == 'A' && rd16(help_text + 2u) == ':');
    confirm_label_value = "Cross";
    hook(0x0011d480u, &config, 1u);
    expect("listen on all", rebinds == 1u && listened == RECOMP_INPUT_BIND_A && listened_device == RECOMP_REBIND_ALL);
    text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("all named", strcmp(texts[0].s, "All Controllers") == 0);
    wr16(CURSORS + 8u, 14u);
    hook(0x0011d480u, &config, 1u);
    expect("default on all", reset_device == RECOMP_REBIND_ALL && rebinds == 1u);
    confirm_pressed = 0u; back_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    back_pressed = 0u;
    expect("back to the devices", rd16(DEPTH) == 3u && rd16(PAGE) == 0x10u);
    /* Four pads make six items: the rows scroll when the cursor leaves them, and wrap. */
    pad_names[1] = "Pad Two";
    wr16(CURSORS + 6u, 3u); text_count = 0u; /* row 3 is port 1's Pad Two -> slot 1 (Type B) */
    hook(0x00096720u, &config, 1u);
    expect("second port pad reads slot 1", strcmp(row_text(0u, true), "FREE") == 0 && strcmp(row_text(0u, false), "L1") == 0);
    wr16(CURSORS + 6u, 4u); nav_delta = 1; text_count = 0u;
    hook(0x0011d480u, &config, 1u);
    hook(0x00096720u, &config, 1u);
    expect("scrolls down", rd16(CURSORS + 6u) == 4u && strcmp(texts[0].s, "All Controllers") == 0 &&
        strcmp(texts[2].s, "Pad Two") == 0 && strcmp(texts[4].s, "DualSense Wireless...") == 0);
    hook(0x0011d480u, &config, 1u);
    expect("wraps to the top", rd16(CURSORS + 6u) == 0u);
    text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("top again", strcmp(texts[0].s, "Keyboard") == 0 && strcmp(texts[4].s, "Controller") == 0);
    nav_delta = -1;
    hook(0x0011d480u, &config, 1u);
    expect("wraps up to the last", rd16(CURSORS + 6u) == 4u);
    nav_delta = 1;
    hook(0x0011d480u, &config, 1u);
    nav_delta = 0;
    pad_names[1] = NULL;
    /* A pad unplugged while the cursor is on its row leaves the cursor on the last item. */
    pad_names[3] = NULL;
    wr16(CURSORS + 6u, 4u);
    hook(0x0011d480u, &config, 1u);
    expect("cursor kept in range", rd16(CURSORS + 6u) == 3u && rd16(DEPTH) == 3u);
    /* Four items in five rows: the fifth row is blank, not a dash. */
    text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("empty row blank", strcmp(texts[3].s, "Controller") == 0 && texts[4].x != 0xa1u);
    pad_names[3] = "DualSense Wireless ControllerÃ©";
    /* A pad's own item opens its plates; A on a plate listens on that device. */
    wr16(CURSORS + 6u, 2u);
    confirm_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    expect("plates", rd16(DEPTH) == 4u && rd16(PAGE) == 0x11u && rd16(CURSORS + 8u) == 0u);
    hook(0x0011d480u, &config, 1u);
    expect("listen", rebinds == 2u && listened == RECOMP_INPUT_BIND_A && listened_device == 1u);
    listening_now = true; confirm_pressed = 0u; nav_delta = 1; text_count = 0u; queued_count = 0u;
    hook(0x0011d480u, &config, 1u);
    hook(0x00096720u, &config, 1u);
    /* Listening, the row asks for the press in place of its action and keycap, and the list keeps still. */
    expect("listening", rd16(CURSORS + 8u) == 0u && strcmp(texts[0].s, "PS5 Controller") == 0 &&
        strcmp(row_text(0u, true), "Press a button") == 0 && strcmp(row_text(0u, false), "") == 0 &&
        strcmp(row_text(1u, false), "W") == 0);
    listening_now = false; nav_delta = 0;
    /* The plates page dots its rows, the cursor's bright. */
    expect("dots", queued_with(0x019a0007u) == 1u && queued_with(0x019a0008u) == 8u);
    /* Down past the ninth row scrolls the list; the d-pad, Start and Back follow the buttons. */
    wr16(CURSORS + 8u, 8u); nav_delta = 1; queued_count = 0u;
    hook(0x0011d480u, &config, 1u);
    nav_delta = 0; text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("scrolls the rows", rd16(CURSORS + 8u) == 9u && strcmp(row_text(0u, true), "KICK") == 0 &&
        strcmp(row_text(8u, true), "Down") == 0 && strcmp(row_text(8u, false), "W") == 0 &&
        queued_with(recomp_rebind_art_sprite(REBIND_ART_ARROW_UP)) == 2u);
    confirm_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    expect("listen on down", rebinds == 3u && listened == RECOMP_INPUT_BIND_DOWN && listened_device == 1u);
    /* Up from the top wraps to Default, the list's last item, scrolled to the bottom. */
    confirm_pressed = 0u; wr16(CURSORS + 8u, 0u);
    hook(0x0011d480u, &config, 1u);
    nav_delta = -1;
    hook(0x0011d480u, &config, 1u);
    nav_delta = 0; text_count = 0u;
    hook(0x00096720u, &config, 1u);
    expect("wraps to default", rd16(CURSORS + 8u) == 14u && strcmp(row_text(0u, true), "NOT USED") == 0 &&
        strcmp(row_text(6u, true), "Start") == 0 && strcmp(row_text(7u, true), "Back") == 0 &&
        strcmp(row_text(8u, false), "") == 0);
    confirm_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    expect("default", reset_device == 1u && rebinds == 3u);
    /* Its pad unplugged while the plates show: they turn to the shared set, not a dead port. */
    const char *const unplugged = pad_names[0];
    pad_names[0] = NULL;
    hook(0x0011d480u, &config, 1u);
    expect("unplugged plates use the shared set", reset_device == RECOMP_REBIND_ALL && rebinds == 3u);
    pad_names[0] = unplugged;
    /* B steps back to the devices, then out of the scene; leaving saves once. */
    confirm_pressed = 0u; back_pressed = 1u;
    const unsigned leaves = scene_leaves;
    hook(0x0011d480u, &config, 1u);
    expect("plates back", rd16(DEPTH) == 3u && rd16(PAGE) == 0x10u && scene_leaves == leaves);
    hook(0x0011d480u, &config, 1u);
    back_pressed = 0u;
    expect("devices back", scene_leaves == leaves + 1u);
    hook(0x0011b260u, NULL, 0u);
    hook(0x0011d480u, &config, 1u);
    expect("leave saves", rebind_saves == 1u && config_leaves == 1u && config_updates == 1u);
    /* With confirm_label NULL, plate help keeps plain "A" instead of host_label's "L1". */
    RecompButtonConfigHost no_confirm = rebind;
    no_confirm.confirm_label = NULL;
    recomp_button_config_install(&no_confirm);
    wr16(DEPTH, 1u); wr16(PAGE, 4u); wr16(CURSORS + 2u, 3u); confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    wr16(DEPTH, 3u); wr16(PAGE, 0x10u); wr16(CURSORS + 6u, 1u);
    hook(0x0011d480u, &config, 1u);
    confirm_pressed = 0u;
    hook(0x00091560u, plate_help, 3u);
    expect("plate help falls back to A when confirm_label is NULL", ascii(help_text) == 'A' && rd16(help_text + 2u) == ':');
    /* The keyboard's first row is its Confirm key: A there listens for it. */
    wr16(DEPTH, 3u); wr16(PAGE, 0x10u); wr16(CURSORS + 6u, 0u); confirm_pressed = 1u;
    hook(0x0011d480u, &config, 1u);
    hook(0x0011d480u, &config, 1u);
    confirm_pressed = 0u;
    expect("listen on confirm", listened == RECOMP_REBIND_MENU + RECOMP_INPUT_MENU_CONFIRM && listened_device == 0u);
    recomp_button_config_install(&rebind);

    expect("unhooked", recomp_pc_settings_lookup_manual(0x0011c590u) == NULL);

    /* Options' SETTINGS titles, group 7's layout nodes 0x18 (the banner's
       label) and 9 (the large title), as DOA2.xbe has them. */
    enum { LAYOUT_GROUPS = 0x00688130u, TITLE_NODES = 0x00687fb0u, SMALL = 0x006875c4u, LARGE = 0x006873e4u };
    static const uint32_t small_node[8] = {0x01010020u, 0x00070009u, 0u, 0x022003d0u, 0x10000000u, 0x3f800000u, 0x3f800000u, 0xffffffffu};
    static const uint32_t large_node[8] = {0x01010020u, 0x0007001fu, 0u, 0x02201a00u, 0x10000000u, 0x3f800000u, 0x3f800000u, 0xffffffffu};
    wr32(LAYOUT_GROUPS + 4u * 7u, TITLE_NODES);
    wr32(TITLE_NODES + 4u * 0x18u, SMALL);
    wr32(TITLE_NODES + 4u * 9u, LARGE);
    memcpy(recomp_memory(SMALL, 32u), small_node, 32u);
    memcpy(recomp_memory(LARGE, 32u), large_node, 32u);
    hook(0x00095a70u, &context, 1u);
    expect("pc settings keeps settings titles", memcmp(recomp_memory(SMALL, 32u), small_node, 32u) == 0 &&
        memcmp(recomp_memory(LARGE, 32u), large_node, 32u) == 0);

    /* Without the Jukebox runner sprite built, the SETTINGS titles stay untouched. */
    language = 1u;
    wr16(DEPTH, 0u); wr16(PAGE, 0u);
    recomp_jukebox_request_page();
    hook(0x0011cfc0u, none, 2u);
    expect("jukebox keeps settings titles until sprite exists", memcmp(recomp_memory(SMALL, 32u), small_node, 32u) == 0 &&
        memcmp(recomp_memory(LARGE, 32u), large_node, 32u) == 0);
    hook(0x0011afd0u, none, 0u);

    /* The Jukebox: once the runner sprite exists, opening page 19 swaps both titles. */
    uint32_t jb_palette_colours = 0u;
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL, 7u, 5u, recomp_runner_palette(&jb_palette_colours));
    jb_opened = jb_closed = 0u;
    wr16(DEPTH, 0u); wr16(PAGE, 0u);
    recomp_jukebox_request_page();
    hook(0x0011cfc0u, none, 2u);
    expect("jukebox opens", jb_opened == 1u && rd16(DEPTH) == 1u && rd16(PAGE) == 19u && rd16(CURSORS + 2u) == 0u);
    const uint32_t jukebox_label = recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL);
    float title_scale;
    memcpy(&title_scale, recomp_memory(LARGE + 0x14u, 4u), 4u);
    expect("jukebox label top left", rd32(SMALL + 4u) == jukebox_label &&
        memcmp(recomp_memory(SMALL + 8u, 24u), &small_node[2], 24u) == 0);
    expect("jukebox large title", rd32(LARGE + 4u) == jukebox_label && rd16(LARGE + 0xcu) == 0x1a00u + 179u * 8u &&
        rd16(LARGE + 0xeu) == 0x220u && *recomp_memory(LARGE + 0x11u, 1u) == 1u && title_scale == 37.0f / 24.0f &&
        memcmp(recomp_memory(LARGE + 0x14u, 4u), recomp_memory(LARGE + 0x18u, 4u), 4u) == 0 &&
        rd32(LARGE + 0x1cu) == 0xffffffffu);
    const uint32_t page19 = 19u;
    expect("jukebox rows", hook(0x0011ac90u, &page19, 1u) == RECOMP_JUKEBOX_ROWS);
    hook(draw, &context, 1u);
    expect("jukebox labels", label_count == RECOMP_JUKEBOX_ROWS && ascii(labels[0]) == 'A' && ascii(labels[3]) == 'M' &&
        rd16(labels[2] + 2u) == 'L');
    expect("jukebox values", value_count == RECOMP_JUKEBOX_ROWS && ascii(values[1]) == 'A' && rd16(values[1] + 10u) == 0u &&
        ascii(values[0]) == 'D');
    jb_track = "Caf\xc3\xa9 \xe6\x97\xa5\xf0\x9f\x8e\xb5";
    hook(draw, &context, 1u);
    expect("UTF-8 names become UTF-16", rd16(values[1] + 6u) == 0xe9u &&
        rd16(values[1] + 10u) == 0x65e5u && rd16(values[1] + 12u) == 0xd83cu && rd16(values[1] + 14u) == 0xdfb5u);
    jb_track = "bad\xc0x";
    hook(draw, &context, 1u);
    expect("invalid UTF-8 is replaced", rd16(values[1] + 6u) == '?' && rd16(values[1] + 8u) == 'x');
    jb_track = "Ayane";
    /* The top list stays hidden beside it. */
    drawn_count = 0u;
    hook(0x00095a70u, &context, 1u);
    expect("no top list", drawn_count == 0u);
    /* Down to Track, right steps it, A plays. */
    nav_delta = 1; step_delta = 1;
    hook(0x0011cfc0u, none, 2u);
    nav_delta = 0; step_delta = 0;
    expect("track stepped", rd16(CURSORS + 2u) == 1u && jb_choice[1] == 1u);
    confirm_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    confirm_pressed = 0u;
    expect("track confirmed", jb_confirmed == 1u);
    const uint32_t help_args[3] = {19u, 1u, 0u};
    hook(0x00091560u, help_args, 3u);
    expect("jukebox help", help_page == 0u && ascii(help_text) == 'H');
    /* Back leaves Options for the main menu, as the top list's back does. */
    const unsigned left_before = left_options;
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    expect("jukebox back", jb_closed == 1u && left_options == left_before + 1u && rd16(DEPTH) == 0u && rd16(PAGE) == 0u);
    /* While Options fades out the top list neither draws nor takes input. */
    const unsigned leaving = left_options;
    back_pressed = 1u;
    hook(0x0011cfc0u, none, 2u);
    back_pressed = 0u;
    expect("no options list while leaving", left_options == leaving);
    hook(0x0011afd0u, none, 0u);
    expect("options init clears jukebox", options_inits == 3u);
    expect("options init restores settings titles", memcmp(recomp_memory(SMALL, 32u), small_node, 32u) == 0 &&
        memcmp(recomp_memory(LARGE, 32u), large_node, 32u) == 0);
    expect("pc page again", hook(0x0011ac90u, &page19, 1u) == 6u); /* HUD, the category it left on */
    /* A fight's QUICK SETTINGS after the Jukebox puts them back too, and safely
       skips restoring when group 7 is unloaded. */
    recomp_jukebox_request_page();
    hook(0x0011cfc0u, none, 2u);
    expect("jukebox titles again", rd32(SMALL + 4u) == jukebox_label && rd32(LARGE + 4u) == jukebox_label);
    wr32(LAYOUT_GROUPS + 4u * 7u, 0u);
    recomp_pc_settings_quick_open();
    expect("unloaded group 7 does not crash or touch guest zero", rd32(0u) == 0u);
    recomp_pc_settings_quick_close();
    wr32(LAYOUT_GROUPS + 4u * 7u, TITLE_NODES);
    memcpy(recomp_memory(SMALL, 32u), small_node, 32u);
    memcpy(recomp_memory(LARGE, 32u), large_node, 32u);
    recomp_jukebox_request_page();
    hook(0x0011cfc0u, none, 2u);
    recomp_pc_settings_quick_open();
    expect("quick settings restores settings titles", memcmp(recomp_memory(SMALL, 32u), small_node, 32u) == 0 &&
        memcmp(recomp_memory(LARGE, 32u), large_node, 32u) == 0);
    recomp_pc_settings_quick_close();

    /* QUICK SETTINGS over a fight: it reads the host's buttons, as the pause
       menu's pad, and draws through the pause menu's plates, header, text and
       description. */
    const RecompPcSettingsHost quick_host = {host_changed, host_closed, NULL,
        quick_plate, quick_title, quick_text, quick_description, quick_buttons, quick_sound};
    recomp_pc_settings_install(&quick_host, choices);
    static const recomp_utf16 quick_title_text[] = u"QUICK SETTINGS";
    const recomp_utf16 *const quick_titles[6] = {quick_title_text, quick_title_text, quick_title_text,
        quick_title_text, quick_title_text, quick_title_text};
    recomp_runner_text_set(RECOMP_RUNNER_TEXT_FIGHT_QUICK, quick_titles);
    wr16(0x008783b8u, 640u);
    expect("quick opens", recomp_pc_settings_quick_open() && recomp_pc_settings_quick_active());
    quick_press(0x4u);   /* Left does nothing on the categories */
    plates = chosen_plates = titles = descriptions = left_texts = centred_texts = right_texts = 0u;
    recomp_pc_settings_quick_draw();
    const int category_x = chosen_x;
    expect("left stays on the categories", chosen_plates == 1u && plates == 6u + 6u && titles == 1u &&
        title_width > 0x1000u && descriptions == 1u && left_texts == 6u && centred_texts == 6u && right_texts == 6u &&
        sounds == 0u);
    quick_press(0x2u);   /* Down: the next category, drawn with its five settings */
    plates = 0u;
    recomp_pc_settings_quick_draw();
    expect("down moves", sounds == 1u && last_sound == 0x23u && plates == 6u + 5u);
    quick_press(0x1u);   /* Up: back to the first */
    quick_press(0x1u);   /* and up again wraps to the last, Controllers, which has five in Quick Settings */
    plates = 0u;
    recomp_pc_settings_quick_draw();
    expect("up wraps", sounds == 3u && plates == 6u + 5u);
    quick_press(0x2u);   /* the first category again */
    plates = chosen_plates = descriptions = left_texts = centred_texts = 0u;
    right_x_max = 0;
    quick_press(0x8u);   /* Right goes in */
    recomp_pc_settings_quick_draw();
    expect("right goes in", chosen_plates == 1u && chosen_x > category_x && plates == 6u + 6u && descriptions == 1u);
    expect("values end inside the plate", right_x_max == chosen_x + 0x17c0 - 0x100);
    expect("quick setting help", strcmp(quick_desc,
        "Windowed, borderless window or exclusive fullscreen. (Next launch)") == 0); /* Display Mode */
    const unsigned mode = recomp_pc_settings_choice(RECOMP_PC_DISPLAY_MODE);
    changed_setting = 99u;
    quick_press(0x8u);   /* Right again steps the row's value */
    expect("right steps a value", recomp_pc_settings_choice(RECOMP_PC_DISPLAY_MODE) != mode &&
        changed_setting == RECOMP_PC_DISPLAY_MODE && last_sound == 0x23u);
    quick_press(0x4u);   /* and Left steps it back */
    expect("left steps back", recomp_pc_settings_choice(RECOMP_PC_DISPLAY_MODE) == mode);
    quick_press(0x4u);   /* wrapping to the last choice */
    const unsigned wrapped = recomp_pc_settings_choice(RECOMP_PC_DISPLAY_MODE);
    expect("steps wrap", wrapped == (mode + 2u) % 3u);
    const unsigned sounds_before = sounds;
    quick_press(0x110u); /* confirm on a setting changes nothing, as PC SETTINGS' */
    expect("confirm on a setting", recomp_pc_settings_choice(RECOMP_PC_DISPLAY_MODE) == wrapped &&
        recomp_pc_settings_quick_active() && sounds == sounds_before);
    quick_press(0x1u);   /* Up wraps the cursor in the settings */
    plates = chosen_plates = 0u;
    recomp_pc_settings_quick_draw();
    expect("cursor in the settings", chosen_plates == 1u && chosen_x > category_x);
    quick_press(0x20u);  /* Back returns to the categories, then closes */
    expect("back to categories", recomp_pc_settings_quick_active() && last_sound == 0x29u);
    closed = 0u;
    quick_press(0x20u);
    expect("back closes and saves", !recomp_pc_settings_quick_active() && closed == 1u);
    expect("confirm enters a category", recomp_pc_settings_quick_open() &&
        (quick_press(0x110u), last_sound == 0x24u));
    quick_press(0x20u);
    closed = 0u;
    quick_press(0x20u);
    expect("an untouched page saves nothing", !recomp_pc_settings_quick_active() && closed == 0u);
    /* Audio's volumes show their numbers, stop at 0 and 100, and go to the
       game's profile byte and setter, as PC SETTINGS' do. */
    *recomp_memory(PROFILE + 0x1au, 1u) = 81u;
    *recomp_memory(PROFILE + 0x1cu, 1u) = 100u;
    recomp_pc_settings_quick_open();
    quick_press(0x2u), quick_press(0x2u), quick_press(0x8u), quick_press(0x2u); /* Audio, then Music */
    right_texts = 0u;
    recomp_pc_settings_quick_draw();
    expect("quick volume text", right_texts == 7u && ascii(right_text[1]) == '8' &&
        rd16(right_text[1] + 2u) == '1' && ascii(right_text[3]) == '1' && rd16(right_text[3] + 4u) == '0');
    volume_set[0] = 999u;
    quick_press(0x8u);
    expect("quick volume steps", recomp_pc_settings_choice(RECOMP_PC_MUSIC_VOLUME) == 82u &&
        *recomp_memory(PROFILE + 0x1au, 1u) == 82u && volume_set[0] == 82u);
    quick_press(0x2u), quick_press(0x2u); /* Voice, at 100 */
    changed_setting = 99u;
    quick_press(0x8u);
    expect("quick volume stops at 100", recomp_pc_settings_choice(RECOMP_PC_VOICE_VOLUME) == 100u &&
        changed_setting == 99u);
    volume_set[2] = 999u;
    quick_press(0x4u);
    expect("quick volume steps down", *recomp_memory(PROFILE + 0x1cu, 1u) == 99u && volume_set[2] == 99u);
    for (unsigned i = 0u; i < 99u; ++i) quick_press(0x4u);
    changed_setting = 99u;
    quick_press(0x4u);
    expect("quick volume stops at 0", recomp_pc_settings_choice(RECOMP_PC_VOICE_VOLUME) == 0u &&
        *recomp_memory(PROFILE + 0x1cu, 1u) == 0u && volume_set[2] == 0u && changed_setting == 99u);
    recomp_pc_settings_quick_close();
    quick_buttons_value = 0x110u;
    expect("no input once closed", (recomp_pc_settings_quick_input(), !recomp_pc_settings_quick_active()));

    /* Controllers: each port and the name of what plays it, which only show. */
    RecompPcSettingsHost named = quick_host;
    named.pad_name = host_pad_name;
    recomp_pc_settings_install(&named, choices);
    pad_names[0] = NULL;
    pad_names[1] = "Xbox Wireless Controller";
    pad_names[2] = pad_names[3] = NULL;
    recomp_pc_settings_quick_open();
    quick_press(0x1u);   /* up wraps to Controllers */
    quick_press(0x8u);   /* and goes in */
    left_texts = right_texts = 0u;
    quick_desc[0] = '\0';
    recomp_pc_settings_quick_draw();
    expect("quick controller rows", left_texts == 5u && right_texts == 5u &&
        strcmp(quick_left[0], "P1") == 0 && strcmp(quick_left[3], "P4") == 0 &&
        strcmp(quick_left[4], "Keyboard") == 0 &&
        strcmp(quick_right[0], "Keyboard") == 0 && strcmp(quick_right[1], "Xbox Wireless Controller") == 0 &&
        strcmp(quick_right[2], "None") == 0 && strcmp(quick_right[3], "None") == 0 &&
        strcmp(quick_right[4], "P1") == 0);
    expect("quick controller help", strcmp(quick_desc,
        "Shows the controller or keyboard assigned to this player port.") == 0);
    changed_setting = 99u;
    sounds = 0u;
    quick_press(0x8u);   /* stepping a controller row changes nothing */
    quick_press(0x4u);
    expect("quick controller rows only show", changed_setting == 99u && sounds == 0u);
    quick_press(0x20u);  /* back to the categories */
    quick_desc[0] = '\0';
    recomp_pc_settings_quick_draw();
    expect("quick category help", strcmp(quick_desc,
        "Connected controllers, keyboard player port and button rebinding.") == 0);
    recomp_pc_settings_quick_close();

    /* Every row's help in every language fits the one-line help bar, even
       with the longest timing note. */
    unsigned longest = 0u, empty = 0u;
    for (unsigned online = 0u; online < 2u; ++online) {
        for (unsigned setting = 0u; setting < RECOMP_PC_SETTING_COUNT; ++setting) {
            recomp_pc_settings_set_live(setting, false);
            recomp_pc_settings_set_after_online(setting, online != 0u);
        }
        for (language = 1u; language <= 5u; ++language) {
            recomp_pc_settings_quick_open();
            for (unsigned c = 0u; c < 6u; ++c) {
                quick_press(0x8u);
                for (unsigned row = 0u; row < 7u; ++row) {
                    quick_desc[0] = '\0';
                    recomp_pc_settings_quick_draw();
                    const unsigned length = (unsigned)strlen(quick_desc);
                    if (length > longest) longest = length;
                    empty += length == 0u;
                    quick_press(0x2u);
                }
                quick_press(0x20u);
                quick_press(0x2u);
            }
            recomp_pc_settings_quick_close();
        }
    }
    language = 1u;
    for (unsigned setting = 0u; setting < RECOMP_PC_SETTING_COUNT; ++setting)
        recomp_pc_settings_set_after_online(setting, false);
    expect("help lines fit", longest > 0u && longest <= 82u && empty == 0u);
    return fails == 0 ? 0 : 1;
}

