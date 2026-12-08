/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "button_config.h"
#include "controller_names.h"
#include "input_host_win32.h"
#include "kernel_abi.h"
#include "rebind.h"
#include "runner_assets.h"

#include <string.h>

/* The Controller page (4, frontend_options_controller_update at 0x11c330)
   has Button Config, Vibration, Analog Command and Default; its handler acts
   on row 0, steps rows 1 and 2 and restores the defaults on the last row.
   Rebind becomes row 3, before Default, and opens Button Config to rebind
   (below). Its layout gains a row record, which the page's draw (0x93d10)
   passes the cursor by address.

   Rebind opens the game's Button Config scene (0x19), which row 0 opens, on
   the keyboard's and host pads' bindings instead of the profile's. Its update
   (0x11d480) is replaced while it rebinds: depth 3 (page 0x10) lists the two
   devices where Type A-D and Free Settings were, and depth 4 (page 0x11)
   lists eight plates and Default as Free Settings does. The plates show A, B,
   X, Y, White, Black, L and R; Left/Right turns them to Up, Down, Left,
   Right, Start and Back, labelled in place of the button icons, with no
   lines to the pad. Its draw (0x96720) keeps the game's art; its texts and
   sprites are swapped as they are drawn.

   The device list is the game's five-row list (Type A to D and Free Settings,
   which a pad type other than 4 asks for). Its items are the keyboard, All
   Controllers (the shared set), then each connected controller by name, which
   the host's draw buffer clears after. A controller's item rebinds its
   model's own set. With four controllers there are six items, and the rows
   scroll as the cursor leaves them. */
enum {
    CONTROLLER_PAGE = 4,
    REBIND_ROW = 3,
    CONTROLLER_ROWS = 5,
    CONTROLLER_RECORDS = CONTROLLER_ROWS + 2, /* rows, then rows 1 and 2's values */

    CURSORS = 0x00df4ac8u,
    DEPTH = 0x00df4ad4u,
    PAGE = 0x00df4ad8u,
    CONTROLLER_LAYOUT = 0x0067adf0u, /* page 4's: four rows, then two values */

    BUTTON_CONFIG_SCENE = 0x19,
    DEVICE_DEPTH = 3, DEVICE_PAGE = 0x10,
    PLATE_DEPTH = 4, PLATE_PAGE = 0x11,
    PLATES = 8, DEFAULT_ROW = 8, PLATE_ROWS = 9, SECOND_SET = 6,
    PLATE_X = 0x252, PLATE_Y = 0x58, PLATE_STEP = 0x22, PLATE_TOP = 0x4d, ICON_X = 500,
    LIST_X = 0xa1, LIST_Y = 0x6b, LIST_STEP = 0x1e,
    NAME_CHARS = 32,
    HELP_CHARS = 96,
    /* The plates say what each pad button does, from the profile's mapping
       (eight codes a slot at +0x1e, 0x14 apart): the action's text id comes
       from a table of the game's, as its Free Settings draw reads them. */
    PROFILE_POINTER = 0x0087cfa8u, ACTIVE_SLOT = 0x00df4adcu, ACTION_TEXTS = 0x00414ea0u,
    PROFILE_MAPPING = 0x1e, PROFILE_SLOT_STEP = 0x14,
    PORTS = RECOMP_INPUT_PORT_COUNT, LIST_ROWS = 5, NO_DEVICE = 99,
    DEVICE_TEXT = 32, /* UTF-16 units of a row's label */
    SPRITE_PLATE = 0x019a0006u, SPRITE_ICONS = 0x019a0009u, SPRITE_ICONS_END = 0x019a0019u,
    SPRITE_ARROW_LEFT = 0x019a0020u, SPRITE_ARROW_RIGHT = 0x019a0021u,
    SPRITE_TYPE_A = 0x019a0000u, SPRITE_FREE = 0x019a0004u, SPRITE_LIST_ARROW = 0x019a0005u,

    CONTROLLER_RESET = 0x00091ca0u, /* page 4's start and enter: zeroes its layout's animation */
    PAGE_LABELS = 0x00091440u,
    CONFIG_UPDATE = 0x0011d480u,
    CONFIG_LEAVE = 0x0011b260u,    /* back to page 4 at depth 1 */
    CONFIG_DRAW = 0x00096720u,
    CONFIG_LIST = 0x000955e0u,     /* the left list */
    PAD_TYPE = 0x000fab80u,        /* (port): 4 makes the list two rows */
    LIST_SPRITE = 0x00097c10u,
    TEXT_DRAW = 0x000978e0u,       /* (text, x, y, layer, fade, brightness, align, scale) */
    CONFIG_SPRITE = 0x00097790u,   /* (sprite, x, y, layer, fade, ...) */
    CONFIG_LINE = 0x000b1700u,     /* a line from the chosen plate to its button */
};

extern void sub_000212E0(void);
extern void sub_0006A3E0(void);
extern void sub_00091440(void);
extern void sub_000955E0(void);
extern void sub_00096720(void);
extern void sub_00097790(void);
extern void sub_000978E0(void);
extern void sub_00097C10(void);
extern void sub_000FAB80(void);
extern void sub_000B1700(void);
extern void sub_0011AB90(void);
extern void sub_0011B260(void);
extern void sub_0011B8D0(void);
extern void sub_0011B9F0(void);
extern void sub_0011BCA0(void);
extern void sub_0011BDA0(void);
extern void sub_0011D480(void);
extern void sub_00134950(void);
extern void sub_00134F50(void);

/* ---- Text ------------------------------------------------------------ */

typedef struct RebindText {
    const recomp_utf16 *rebind, *rebind_help; /* the Controller page's row */
    /* The devices, the second plates, the help lines (devices, plates,
       listening) and the listening plate. */
    const recomp_utf16 *devices[3], *labels[SECOND_SET], *helps[3], *press[2];
} RebindText;

/* English, French, German, Italian and Spanish; Japanese shows English. */
static const RebindText REBIND_LANGUAGES[5] = {
    {u"Rebind", u"Change keyboard keys and in-fight controller buttons.",
     {u"Keyboard", u"Controller", u"All Controllers"}, {u"Up", u"Down", u"Left", u"Right", u"Start", u"Back"},
     {u"Choose the keyboard or the controllers.", u"A: change. Left/Right: more buttons.",
      u"Press the new key or button. The other device cancels."},
     {u"Press a key", u"Press a button"}},
    {u"R\u00e9assigner", u"Modifier les touches du clavier et les boutons de manette en combat.",
     {u"Clavier", u"Manette", u"Toutes les manettes"}, {u"Haut", u"Bas", u"Gauche", u"Droite", u"Start", u"Back"},
     {u"Choisissez le clavier ou les manettes.", u"A : modifier. Gauche/Droite : autres boutons.",
      u"Appuyez sur la nouvelle touche ou le nouveau bouton. L'autre appareil annule."},
     {u"Une touche...", u"Un bouton..."}},
    {u"Tastenbelegung", u"Tastaturtasten und Controller-Tasten im Kampf \u00e4ndern.",
     {u"Tastatur", u"Controller", u"Alle Controller"}, {u"Hoch", u"Runter", u"Links", u"Rechts", u"Start", u"Back"},
     {u"W\u00e4hle die Tastatur oder die Controller.", u"A: \u00e4ndern. Links/Rechts: weitere Tasten.",
      u"Dr\u00fccke die neue Taste. Das andere Ger\u00e4t bricht ab."},
     {u"Taste...", u"Knopf..."}},
    {u"Riassegna", u"Cambia i tasti della tastiera e i pulsanti del controller in lotta.",
     {u"Tastiera", u"Controller", u"Tutti i controller"}, {u"Su", u"Gi\u00f9", u"Sinistra", u"Destra", u"Start", u"Back"},
     {u"Scegli la tastiera o i controller.", u"A: cambia. Sinistra/Destra: altri pulsanti.",
      u"Premi il nuovo tasto o pulsante. L'altro dispositivo annulla."},
     {u"Un tasto...", u"Un pulsante..."}},
    {u"Reasignar", u"Cambia las teclas y los botones del mando en combate.",
     {u"Teclado", u"Mando", u"Todos los mandos"}, {u"Arriba", u"Abajo", u"Izquierda", u"Derecha", u"Start", u"Back"},
     {u"Elige el teclado o los mandos.", u"A: cambiar. Izquierda/Derecha: m\u00e1s botones.",
      u"Pulsa la nueva tecla o bot\u00f3n. El otro dispositivo cancela."},
     {u"Una tecla...", u"Un bot\u00f3n..."}},
};

/* The messages this screen adds after PC SETTINGS': the Controller page's
   row, then its devices, the second plates, the help lines and the
   listening plate. */
enum {
    MSG_REBIND = 0, MSG_REBIND_HELP, MSG_DEVICES,
    MSG_LABELS = MSG_DEVICES + 3, MSG_HELPS = MSG_LABELS + SECOND_SET,
    MSG_PRESS = MSG_HELPS + 3, MSG_COUNT = MSG_PRESS + 2
};
enum { HELP_DEVICES, HELP_PLATES, HELP_LISTEN };
_Static_assert(RECOMP_RUNNER_TEXT_BUTTON_CONFIG + MSG_COUNT <= RECOMP_RUNNER_TEXT_QUIT,
    "Button Config text stays below the next module's");

/* ---- State ----------------------------------------------------------- */

static RecompButtonConfigHost host;
static uint32_t controller_layout; /* page 4's with Rebind: CONTROLLER_RECORDS, then 0 */
static bool rebinding;             /* Button Config shows the bindings */
static bool from_pc_settings;      /* return to PC SETTINGS (page 19) when leaving */
static bool drawing_config;        /* ... and its draw is running */
static bool drawing_list;          /* ... and its left list's */
static bool drawing_labels;        /* the Controller page's labels are being drawn */
static uint32_t plate_set;         /* guest u16: 0 the eight buttons, 1 the d-pad, Start and Back */
static uint32_t plate_names;       /* guest UTF-16, NAME_CHARS per plate */
static uint32_t help_text;         /* guest UTF-16, HELP_PLATES with the pad's own button name */

static void update_rebind_help(void);
static uint32_t device_names;      /* guest UTF-16, DEVICE_TEXT per list row, clear but while the list draws */
static unsigned list_top;          /* the device list's first item on its top row */
static unsigned chosen;            /* the device whose plates are showing */

/* ---- Guest helpers --------------------------------------------------- */

static void set_arg(unsigned i, uint32_t value) { *recomp_memory_u32(recomp_runtime.registers.esp + 4u * i) = value; }
static uint16_t u16(uint32_t address) { return *recomp_memory_u16(address); }
static void set_u16(uint32_t address, uint16_t v) { *recomp_memory_u16(address) = v; }
static void set_u32(uint32_t address, uint32_t v) { *recomp_memory_u32(address) = v; }
static uint32_t call1(RecompFunction function, uint32_t a) { return kernel_call_lifted(function, &a, 1u); }

static unsigned game_language(void) { return kernel_call_lifted(sub_000212E0, NULL, 0u) & 0xffu; }

/* A message's text in the game's language. */
static uint32_t text_for(unsigned message)
{
    uint32_t text = 0u;
    recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_BUTTON_CONFIG + message, game_language(), &text);
    return text;
}

/* ---- Install --------------------------------------------------------- */

void recomp_button_config_install(const RecompButtonConfigHost *with)
{
    host = *with;
    rebinding = from_pc_settings = drawing_config = drawing_list = drawing_labels = false;
    controller_layout = recomp_runner_alloc(28u * CONTROLLER_RECORDS + 4u, 4u);
    plate_set = recomp_runner_alloc(2u, 4u);
    plate_names = recomp_runner_alloc(2u * NAME_CHARS * PLATES, 4u);
    help_text = recomp_runner_alloc(2u * HELP_CHARS, 4u);
    device_names = recomp_runner_alloc(2u * DEVICE_TEXT * LIST_ROWS, 4u);

    /* Page 4's rows, Default's again 26 lower as row 4, then its two values. */
    for (unsigned record = 0u; record < CONTROLLER_RECORDS; ++record) {
        const unsigned from = record <= REBIND_ROW ? record : record - 1u;
        const uint32_t to = controller_layout + 28u * record;
        memcpy(recomp_memory(to, 28u), recomp_memory(CONTROLLER_LAYOUT + 28u * from, 28u), 28u);
        if (record == CONTROLLER_ROWS - 1u) {
            set_u32(to, *recomp_memory_u32(to) + (26u << 16));
            set_u32(to + 4u, *recomp_memory_u32(to + 4u) + (26u << 16));
        }
    }
    set_u32(controller_layout + 28u * CONTROLLER_RECORDS, 0u);

    static const recomp_utf16 *texts[5][MSG_COUNT];
    for (unsigned l = 0u; l < 5u; ++l) {
        const RebindText *t = &REBIND_LANGUAGES[l];
        unsigned m = 0u;
        texts[l][m++] = t->rebind;
        texts[l][m++] = t->rebind_help;
        for (unsigned i = 0u; i < 3u; ++i) texts[l][m++] = t->devices[i];
        for (unsigned i = 0u; i < SECOND_SET; ++i) texts[l][m++] = t->labels[i];
        for (unsigned i = 0u; i < 3u; ++i) texts[l][m++] = t->helps[i];
        for (unsigned i = 0u; i < 2u; ++i) texts[l][m++] = t->press[i];
    }
    for (unsigned m = 0u; m < MSG_COUNT; ++m) {
        const recomp_utf16 *text[6];
        for (unsigned l = 0u; l < 6u; ++l) text[l] = texts[l >= 2u ? l - 1u : 0u][m];
        recomp_runner_text_set(RECOMP_RUNNER_TEXT_BUTTON_CONFIG + m, text);
    }
    /* The plate help names the device's own confirm button; the draw rewrites
       this buffer as it changes language or from the keyboard to a pad. */
    recomp_runner_text_set_address(RECOMP_RUNNER_TEXT_BUTTON_CONFIG + MSG_HELPS + HELP_PLATES, help_text);
}

/* ---- The Controller page's row --------------------------------------- */

static void open_rebind_scene(bool from_pc)
{
    /* As row 0 opens Button Config, on the device list. */
    call1(sub_00134F50, BUTTON_CONFIG_SCENE);
    set_u16(DEPTH, DEVICE_DEPTH);
    set_u16(PAGE, DEVICE_PAGE);
    set_u16(CURSORS + 2u * DEVICE_DEPTH, 0u);
    list_top = 0u;
    from_pc_settings = from_pc;
    rebinding = true;
}

bool recomp_button_config_open_from_pc(void)
{
    if (host.listen == NULL) return false;
    open_rebind_scene(true);
    return true;
}

bool recomp_button_config_input(void)
{
    if (u16(PAGE) != CONTROLLER_PAGE || host.listen == NULL ||
        u16(CURSORS + 2u * u16(DEPTH)) != REBIND_ROW || (call1(sub_0011BDA0, 1u) & 0xffu) == 0u)
        return false;
    open_rebind_scene(false);
    return true;
}

bool recomp_button_config_rows(uint16_t page, uint32_t *rows)
{
    if (page != CONTROLLER_PAGE) return false;
    *rows = CONTROLLER_ROWS;
    return true;
}

uint32_t recomp_button_config_layout(uint16_t page)
{
    return page == CONTROLLER_PAGE ? controller_layout : 0u;
}

uint32_t recomp_button_config_cursor(uint32_t template_address)
{
    return template_address == CONTROLLER_LAYOUT ? controller_layout : 0u;
}

/* 0x910a0 (page, row): the Rebind row's label, and the rows after it are the
   game's one row earlier. */
bool recomp_button_config_text(void)
{
    if (!drawing_labels || (uint16_t)kernel_arg(1u) != CONTROLLER_PAGE) return false;
    const uint32_t row = kernel_arg(2u);
    if (row == REBIND_ROW) {
        kernel_return_caller_cleanup(text_for(MSG_REBIND));
        return true;
    }
    if (row > REBIND_ROW) set_arg(2u, row - 1u);
    return false;
}

unsigned recomp_button_config_help(uint16_t page, uint16_t row, uint32_t args[3])
{
    if (page == CONTROLLER_PAGE) {
        if (row == REBIND_ROW) {
            args[0] = 0u;
            args[1] = 0u;
            return RECOMP_RUNNER_TEXT_BUTTON_CONFIG + MSG_REBIND_HELP;
        }
        if (row > REBIND_ROW) args[1] = row - 1u;
    } else if (rebinding && (page == DEVICE_PAGE || page == PLATE_PAGE)) {
        args[0] = 0u;
        args[1] = 0u;
        const unsigned help = page == DEVICE_PAGE ? HELP_DEVICES : host.listening() ? HELP_LISTEN : HELP_PLATES;
        if (help == HELP_PLATES) update_rebind_help();
        return RECOMP_RUNNER_TEXT_BUTTON_CONFIG + MSG_HELPS + help;
    }
    return 0u;
}

/* ---- Button Config, rebinding ---------------------------------------- */

static const uint8_t PLATE_BINDINGS[2][PLATES] = {
    {RECOMP_INPUT_BIND_A, RECOMP_INPUT_BIND_B, RECOMP_INPUT_BIND_X, RECOMP_INPUT_BIND_Y,
     RECOMP_INPUT_BIND_WHITE, RECOMP_INPUT_BIND_BLACK, RECOMP_INPUT_BIND_LTRIG, RECOMP_INPUT_BIND_RTRIG},
    {RECOMP_INPUT_BIND_UP, RECOMP_INPUT_BIND_DOWN, RECOMP_INPUT_BIND_LEFT, RECOMP_INPUT_BIND_RIGHT,
     RECOMP_INPUT_BIND_START, RECOMP_INPUT_BIND_BACK, RECOMP_INPUT_BIND_COUNT, RECOMP_INPUT_BIND_COUNT},
};

/* A pad is on this port. */
static bool pad_on(unsigned port) { return host.pad_name != NULL && host.pad_name(port) != NULL; }

/* The list's items: the keyboard, All Controllers, then each connected pad by port. */
static unsigned item_count(void)
{
    unsigned count = 2u;
    for (unsigned port = 0u; port < PORTS; ++port) count += pad_on(port);
    return count;
}

/* An item's device: 0 the keyboard, a port + 1, or RECOMP_REBIND_ALL; NO_DEVICE past the last. */
static unsigned item_device(unsigned item)
{
    if (item < 2u) return item == 0u ? 0u : RECOMP_REBIND_ALL;
    unsigned seen = 2u;
    for (unsigned port = 0u; port < PORTS; ++port)
        if (pad_on(port) && seen++ == item) return port + 1u;
    return NO_DEVICE;
}

/* The plates' device; a pad unplugged while its plates show falls back to the shared set. */
static unsigned live_chosen(void)
{
    if (chosen != 0u && chosen != RECOMP_REBIND_ALL && !pad_on(chosen - 1u)) chosen = RECOMP_REBIND_ALL;
    return chosen;
}

/* The device the game's screen shows: the plates' own, or the list's cursor's. */
static unsigned shown_device(void)
{
    return u16(PAGE) == PLATE_PAGE ? live_chosen() : item_device(list_top + u16(CURSORS + 2u * DEVICE_DEPTH));
}

/* A device's label on a list row, as guest text: the keyboard, All Controllers, a
   controller's name as the game's font can draw it, or - for no device. */
static uint32_t device_label(unsigned which, unsigned row)
{
    if (which == 0u || which == RECOMP_REBIND_ALL) return text_for(MSG_DEVICES + (which == 0u ? 0u : 2u));
    char name[RECOMP_CONTROLLER_NAME_MAX + 1];
    const char *pad = which <= PORTS && host.pad_name != NULL ? host.pad_name(which - 1u) : NULL;
    if (pad != NULL && !recomp_controller_name(pad, name)) return text_for(MSG_DEVICES + 1u);
    const uint32_t text = device_names + 2u * DEVICE_TEXT * row;
    const char *shown = pad != NULL ? name : "-";
    unsigned i = 0u;
    for (; shown[i] != '\0'; ++i) set_u16(text + 2u * i, (uint8_t)shown[i]);
    set_u16(text + 2u * i, 0u);
    return text;
}

/* The device list's input: the cursor moves through the items, and the rows
   scroll when there are more items than rows. */
static void move_list(void)
{
    const unsigned items = item_count(), rows = items < LIST_ROWS ? items : LIST_ROWS;
    const uint32_t cursor = CURSORS + 2u * DEVICE_DEPTH;
    if (list_top + rows > items) list_top = items - rows;
    if (u16(cursor) >= rows) set_u16(cursor, (uint16_t)(rows - 1u));
    const unsigned before = list_top + u16(cursor);
    const uint32_t navigate[2] = {cursor, rows};
    const uint32_t moved = kernel_call_lifted(sub_0011B8D0, navigate, 2u);
    if (moved == 0u) return;
    const unsigned now = (before + (moved == 0xffffffffu ? items - 1u : 1u)) % items;
    if (now < list_top) list_top = now;
    else if (now >= list_top + LIST_ROWS) list_top = now - (LIST_ROWS - 1u);
    set_u16(cursor, (uint16_t)(now - list_top));
}
/* The device list previews the first plates. */
static unsigned shown_set(void) { return u16(PAGE) == PLATE_PAGE ? u16(plate_set) & 1u : 0u; }
/* RECOMP_INPUT_BIND_COUNT for a plate the second set leaves out. */
static unsigned plate_binding(unsigned row) { return row < PLATES ? PLATE_BINDINGS[shown_set()][row] : RECOMP_INPUT_BIND_COUNT; }
/* The plate row a Button Config sprite or text at y belongs to; PLATES for none. */
static unsigned plate_row(uint32_t y) { return y >= PLATE_TOP && (y - PLATE_TOP) / PLATE_STEP < PLATES ? (y - PLATE_TOP) / PLATE_STEP : PLATES; }

/* The plate help's "A: ..." names the confirm button in each language; a
   PlayStation pad prints its own name there. The keyboard's line stays as
   the game has it. */
static void update_rebind_help(void)
{
    const unsigned language = game_language();
    const RebindText *t = &REBIND_LANGUAGES[language >= 2u && language <= 5u ? language - 1u : 0u];
    const recomp_utf16 *source = t->helps[HELP_PLATES];
    unsigned out = 0u;
    bool substituted = false;
    const unsigned device = shown_device();
    if (device != 0u && device != NO_DEVICE && host.confirm_label != NULL) {
        const char *label = host.confirm_label();
        if (label != NULL) {
            substituted = true;
            for (; *label != '\0' && out + 1u < HELP_CHARS; ++label)
                set_u16(help_text + 2u * out++, (uint8_t)*label);
        }
    }
    if (substituted && source[0] == (recomp_utf16)'A') ++source;
    for (unsigned i = 0u; source[i] != 0u && out + 1u < HELP_CHARS; ++i)
        set_u16(help_text + 2u * out++, source[i]);
    set_u16(help_text + 2u * out, 0u);
}

static void draw_text(uint32_t text, uint32_t x, uint32_t y, uint32_t fade, uint32_t brightness, uint32_t align)
{
    const uint32_t args[8] = {text, x, y, 3u, fade, brightness, align, 0x3f59999au};
    kernel_call_lifted(sub_000978E0, args, 8u);
}

/* The game's text for what a plate's pad button does in the shown device's
   profile (F+P, KICK, FREE...); 0 for none. Its Free Settings draw reads the
   same slots: A..Y at 7..4, White/Black at 2/3, and L/R at 1/0. */
static uint32_t plate_action(unsigned row, unsigned device)
{
    static const uint8_t ENTRY_OF_ROW[PLATES] = {7, 6, 5, 4, 2, 3, 1, 0};
    static const uint8_t ACTION_OF_CODE[8] = {7, 0, 1, 3, 2, 4, 5, 6}; /* code 0 -> 7: not used */
    const uint32_t profile = *recomp_memory_u32(PROFILE_POINTER);
    const unsigned slot = device >= 1u && device <= PORTS ? device - 1u
        : device == 0u && host.keyboard_port != NULL ? host.keyboard_port()
        : u16(ACTIVE_SLOT);
    if (profile == 0u || row >= PLATES || slot >= PORTS) return 0u;
    const unsigned code = u16(profile + PROFILE_MAPPING + PROFILE_SLOT_STEP * slot + 2u * ENTRY_OF_ROW[row]);
    const uint32_t message[2] = {u16(ACTION_TEXTS + 2u * ACTION_OF_CODE[code < 8u ? code : 0u]), 0xffu};
    return kernel_call_lifted(sub_0006A3E0, message, 2u);
}

/* What a plate's button does and what presses it ("F+P = Z"), as text in the
   plate's own buffer. The second set's Up to Back have no action. */
static uint32_t plate_name(unsigned row, unsigned binding)
{
    const uint32_t text = plate_names + 2u * NAME_CHARS * row;
    const unsigned device = shown_device();
    const char *name = host.label != NULL ? host.label(binding, device) : host.bound(binding, device);
    if (name == NULL) name = "-";
    const uint32_t action = shown_set() == 0u ? plate_action(row, device) : 0u;
    unsigned i = 0u;
    for (; action != 0u && u16(action + 2u * i) != 0u && i + 1u < NAME_CHARS / 2u; ++i)
        set_u16(text + 2u * i, u16(action + 2u * i));
    if (i != 0u)
        for (const char *join = " = "; *join != '\0' && i + 1u < NAME_CHARS; ++join)
            set_u16(text + 2u * i++, (uint8_t)*join);
    for (unsigned n = 0u; name[n] != '\0' && i + 1u < NAME_CHARS; ++n) set_u16(text + 2u * i++, (uint8_t)name[n]);
    set_u16(text + 2u * i, 0u);
    return text;
}

static void config_update(void)
{
    if (!rebinding) {
        sub_0011D480();
        return;
    }
    if (*recomp_memory_u32(kernel_arg(1u) + 0x20u) == 1u) kernel_call_lifted(sub_0011AB90, NULL, 0u);
    const uint32_t back[2] = {0u, 0u};
    if (u16(DEPTH) == DEVICE_DEPTH) {
        move_list();
        if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
            call1(sub_00134950, 1u);
        } else if ((call1(sub_0011BDA0, 1u) & 0xffu) != 0u && item_device(list_top + u16(CURSORS + 2u * DEVICE_DEPTH)) != NO_DEVICE) {
            chosen = item_device(list_top + u16(CURSORS + 2u * DEVICE_DEPTH));
            set_u16(DEPTH, PLATE_DEPTH);
            set_u16(PAGE, PLATE_PAGE);
            set_u16(CURSORS + 2u * PLATE_DEPTH, 0u);
            set_u16(plate_set, 0u);
        }
    } else if (u16(DEPTH) == PLATE_DEPTH && !host.listening()) {
        const uint32_t cursor = CURSORS + 2u * PLATE_DEPTH;
        const uint32_t navigate[2] = {cursor, PLATE_ROWS};
        const uint32_t moved = kernel_call_lifted(sub_0011B8D0, navigate, 2u);
        const uint32_t step[4] = {plate_set, 2u, 1u, 0u};
        kernel_call_lifted(sub_0011B9F0, step, 4u);
        /* The second set's two missing plates are stepped over. */
        if (u16(cursor) < PLATES && plate_binding(u16(cursor)) == RECOMP_INPUT_BIND_COUNT)
            set_u16(cursor, moved == 0xffffffffu ? SECOND_SET - 1u : DEFAULT_ROW);
        if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
            set_u16(DEPTH, DEVICE_DEPTH);
            set_u16(PAGE, DEVICE_PAGE);
        } else if ((call1(sub_0011BDA0, 1u) & 0xffu) != 0u) {
            const unsigned row = u16(cursor);
            if (row == DEFAULT_ROW) host.reset(live_chosen());
            else host.listen(plate_binding(row), live_chosen());
        }
    }
    kernel_return_caller_cleanup(1u);
}

static void config_leave(void)
{
    const bool back_to_pc = rebinding && from_pc_settings;
    if (rebinding) host.closed();
    rebinding = false;
    from_pc_settings = false;
    sub_0011B260();
    if (back_to_pc) {
        set_u16(DEPTH, 1u);
        set_u16(PAGE, 19u);
    }
}

/* 0x91440 draws a page's labels through 0x910a0; the Controller page's
   Rebind row and the rows after it are ours. */
static void page_labels(void)
{
    drawing_labels = (uint16_t)kernel_arg(1u) == CONTROLLER_PAGE;
    sub_00091440();
    drawing_labels = false;
}

static void controller_reset(void)
{
    for (unsigned record = 0u; record < CONTROLLER_RECORDS; ++record)
        set_u32(controller_layout + record * 28u + 0xcu, 0u);
    kernel_return_caller_cleanup(0u);
}

static void config_draw(void)
{
    drawing_config = rebinding;
    sub_00096720();
    drawing_config = false;
}

static void config_list(void)
{
    drawing_list = drawing_config;
    sub_000955E0();
    drawing_list = false;
    memset(recomp_memory(device_names, 2u * DEVICE_TEXT * LIST_ROWS), 0, 2u * DEVICE_TEXT * LIST_ROWS);
}

static void pad_type(void)
{
    if (drawing_list) kernel_return_caller_cleanup(0u); /* not 4: the five-row list */
    else sub_000FAB80();
}

/* 0x97c10 (sprite, x, y, layer, fade, brightness, ...): the list's labels
   (one per row, then Free Settings) become the devices' names; its arrow goes.
   On the plates page the one label left names the chosen device. */
static void list_sprite(void)
{
    const uint32_t id = kernel_arg(1u);
    const bool label = id >= SPRITE_TYPE_A && id <= SPRITE_FREE;
    if (!drawing_list || (!label && id != SPRITE_LIST_ARROW)) {
        sub_00097C10();
        return;
    }
    if (label) {
        const unsigned row = u16(PAGE) == PLATE_PAGE ? 0u : id - SPRITE_TYPE_A;
        const unsigned device = u16(PAGE) == PLATE_PAGE ? live_chosen() : item_device(list_top + row);
        if (device != NO_DEVICE) /* a row past the last item stays blank */
            draw_text(device_label(device, row), LIST_X, LIST_Y + LIST_STEP * row, kernel_arg(5u), kernel_arg(6u), 1u);
    }
    kernel_return_caller_cleanup(0u);
}

/* 0x978e0: a plate's text names what presses its button. */
static void config_text(void)
{
    if (drawing_config && kernel_arg(2u) == PLATE_X && plate_row(kernel_arg(3u)) < PLATES) {
        const unsigned row = plate_row(kernel_arg(3u)), binding = plate_binding(row);
        if (binding == RECOMP_INPUT_BIND_COUNT) {
            kernel_return_caller_cleanup(0u);
            return;
        }
        const bool asking = u16(PAGE) == PLATE_PAGE && row == u16(CURSORS + 2u * PLATE_DEPTH) && host.listening();
        set_arg(1u, asking ? text_for(MSG_PRESS + (shown_device() > 0u)) : plate_name(row, binding));
    }
    sub_000978E0();
}

/* 0x97790: the second set hides its missing plates, and its labels take the
   button icons' place; the value arrows go. */
static void config_sprite(void)
{
    if (drawing_config) {
        const uint32_t id = kernel_arg(1u);
        const unsigned row = plate_row(kernel_arg(3u));
        const bool icon = kernel_arg(2u) == ICON_X && id >= SPRITE_ICONS && id < SPRITE_ICONS_END;
        const bool plate = id == SPRITE_PLATE || id == SPRITE_PLATE + 1u || id == SPRITE_PLATE + 2u;
        if (id == SPRITE_ARROW_LEFT || id == SPRITE_ARROW_RIGHT ||
            ((icon || plate) && row < PLATES && plate_binding(row) == RECOMP_INPUT_BIND_COUNT)) {
            kernel_return_caller_cleanup(0u);
            return;
        }
        if (icon && shown_set() == 1u && row < PLATES) {
            draw_text(text_for(MSG_LABELS + row), ICON_X, PLATE_Y + PLATE_STEP * row, kernel_arg(5u), 0x3f800000u, 0u);
            kernel_return_caller_cleanup(0u);
            return;
        }
    }
    sub_00097790();
}

static void config_line(void)
{
    if (drawing_config && shown_set() == 1u) kernel_return_caller_cleanup(0u);
    else sub_000B1700();
}

RecompFunction recomp_button_config_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case PAGE_LABELS: return page_labels;
    case CONTROLLER_RESET: return controller_reset;
    case CONFIG_UPDATE: return config_update;
    case CONFIG_LEAVE: return config_leave;
    case CONFIG_DRAW: return config_draw;
    case CONFIG_LIST: return config_list;
    case PAD_TYPE: return pad_type;
    case LIST_SPRITE: return list_sprite;
    case TEXT_DRAW: return config_text;
    case CONFIG_SPRITE: return config_sprite;
    case CONFIG_LINE: return config_line;
    default: return NULL;
    }
}
