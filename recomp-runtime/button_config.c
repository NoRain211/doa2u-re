/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "button_config.h"
#include "controller_names.h"
#include "input_host_win32.h"
#include "kernel_abi.h"
#include "rebind.h"
#include "rebind_art.h"
#include "runner_assets.h"

#include <math.h>
#include <string.h>

/* The Controller page (4, frontend_options_controller_update at 0x11c330)
   has Button Config, Vibration, Analog Command and Default; its handler acts
   on row 0, steps rows 1 and 2 and restores the defaults on the last row.
   Rebind becomes row 3, before Default, and opens Button Config to rebind
   (below). Its layout gains a row record, which the page's draw (0x93d10)
   passes the cursor by address.

   Rebind opens the game's Button Config scene (0x19), which row 0 opens, on
   the keyboard's and host pads' bindings instead of the profile's. Its update
   (0x11d480) is replaced while it rebinds: depth 3 (page 0x10) lists the
   devices where Type A-D and Free Settings were, and depth 4 (page 0x11)
   moves through one list of every binding and Default. Its draw (0x96720)
   keeps the device list and the pad picture, which moves under the list;
   its plates, icons and lines to the pad are dropped, and the rows are
   drawn here instead: nine of the list at a time beside a scroll bar, each
   a wide plate with what the button does (F, P and K bubbles, or a d-pad
   arrow), its action and what presses it (a pad's button or a keycap).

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
    PLATES = 8, LABELS = 6, BINDINGS = PLATES + LABELS, ITEMS = BINDINGS + 1, DEFAULT_ITEM = BINDINGS,
    PLATE_X = 0x252, /* the game's plate texts, dropped */
    LIST_X = 0xa1, LIST_Y = 0x6b, LIST_STEP = 0x1e,
    /* The rows, in the game's 720x480 menu space: nine at the game's plate
       spacing, from the device list's right to where its plates end. */
    VISIBLE = 9, ROW_TOP = 0x4d, ROW_STEP = 0x22, ROW_H = 30,
    ROW_LEFT = 268, ROW_RIGHT = 0x1ed + 171,
    ICONS_END = ROW_LEFT + 88, BAR_END = ROW_RIGHT - 43, GLYPH_X = BAR_END + 25,
    SCROLL_X = ROW_RIGHT + 6, SCROLL_H = VISIBLE * ROW_STEP - 4,
    /* The pad picture (Duke, Controller S or arcade stick) under the list. */
    PICTURE_FIRST = 0x019a0019u, PICTURE_LAST = 0x019a001fu, PICTURE_Y = 0x68, PICTURE_TOP = 262,
    NAME_CHARS = 16,
    HELP_CHARS = 96,
    /* The plates say what each pad button does, from the profile's mapping
       (eight codes a slot at +0x1e, 0x14 apart): the action's text id comes
       from a table of the game's, as its Free Settings draw reads them. */
    PROFILE_POINTER = 0x0087cfa8u, ACTIVE_SLOT = 0x00df4adcu, ACTION_TEXTS = 0x00414ea0u,
    PROFILE_MAPPING = 0x1e, PROFILE_SLOT_STEP = 0x14,
    PORTS = RECOMP_INPUT_PORT_COUNT, LIST_ROWS = 5, NO_DEVICE = 99,
    DEVICE_TEXT = 32, /* UTF-16 units of a row's label */
    /* The game's plate, its dots (0x7 chosen, 0x8 not) and A, B, X, Y icons. */
    SPRITE_PLATE = 0x019a0006u, SPRITE_DOT = 0x019a0007u, SPRITE_DOT_OFF = 0x019a0008u, SPRITE_ICONS = 0x019a0009u,
    SPRITE_ICONS_END = 0x019a0019u, SPRITE_ARROW_LEFT = 0x019a0020u, SPRITE_ARROW_RIGHT = 0x019a0021u,
    SPRITE_TYPE_A = 0x019a0000u, SPRITE_FREE = 0x019a0004u, SPRITE_LIST_ARROW = 0x019a0005u,
    DEFAULT_TEXT = 0x31b, /* the game's DEFAULT, its Free Settings' last plate */
    DIM = 0x003c2c50u, /* the game's brightness for an unchosen plate's text */
    FLIP_X = 0x01000000u, FLIP_Y = 0x02000000u,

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
extern void sub_000B1060(void);
extern void sub_000B1700(void);
extern void sub_0011AB90(void);
extern void sub_0011B260(void);
extern void sub_0011B8D0(void);
extern void sub_0011BCA0(void);
extern void sub_0011BDA0(void);
extern void sub_0011D480(void);
extern void sub_00134950(void);
extern void sub_00134F50(void);

/* ---- Text ------------------------------------------------------------ */

typedef struct RebindText {
    const recomp_utf16 *rebind, *rebind_help; /* the Controller page's row */
    /* The devices, the rows past the eight buttons, the help lines (devices,
       rows, listening) and the listening row. */
    const recomp_utf16 *devices[3], *labels[LABELS], *helps[3], *press[2];
    const recomp_utf16 *menu[RECOMP_INPUT_MENU_COUNT]; /* the keyboard's menu keys' rows */
} RebindText;

/* English, French, German, Italian and Spanish; Japanese shows English. */
static const RebindText REBIND_LANGUAGES[5] = {
    {u"Rebind", u"Change keyboard keys and in-fight controller buttons.",
     {u"Keyboard", u"Controller", u"All Controllers"}, {u"Up", u"Down", u"Left", u"Right", u"Start", u"Back"},
     {u"Choose the keyboard or the controllers.", u"A: change.",
      u"Press the new key or button. The other device cancels."},
     {u"Press a key", u"Press a button"}, {u"Confirm", u"Cancel"}},
    {u"R\u00e9assigner", u"Modifier les touches du clavier et les boutons de manette en combat.",
     {u"Clavier", u"Manette", u"Toutes les manettes"}, {u"Haut", u"Bas", u"Gauche", u"Droite", u"Start", u"Back"},
     {u"Choisissez le clavier ou les manettes.", u"A : modifier.",
      u"Appuyez sur la nouvelle touche ou le nouveau bouton. L'autre appareil annule."},
     {u"Une touche...", u"Un bouton..."}, {u"Valider", u"Annuler"}},
    {u"Tastenbelegung", u"Tastaturtasten und Controller-Tasten im Kampf \u00e4ndern.",
     {u"Tastatur", u"Controller", u"Alle Controller"}, {u"Hoch", u"Runter", u"Links", u"Rechts", u"Start", u"Back"},
     {u"W\u00e4hle die Tastatur oder die Controller.", u"A: \u00e4ndern.",
      u"Dr\u00fccke die neue Taste. Das andere Ger\u00e4t bricht ab."},
     {u"Taste...", u"Knopf..."}, {u"Best\u00e4tigen", u"Abbrechen"}},
    {u"Riassegna", u"Cambia i tasti della tastiera e i pulsanti del controller in lotta.",
     {u"Tastiera", u"Controller", u"Tutti i controller"}, {u"Su", u"Gi\u00f9", u"Sinistra", u"Destra", u"Start", u"Back"},
     {u"Scegli la tastiera o i controller.", u"A: cambia.",
      u"Premi il nuovo tasto o pulsante. L'altro dispositivo annulla."},
     {u"Un tasto...", u"Un pulsante..."}, {u"Conferma", u"Annulla"}},
    {u"Reasignar", u"Cambia las teclas y los botones del mando en combate.",
     {u"Teclado", u"Mando", u"Todos los mandos"}, {u"Arriba", u"Abajo", u"Izquierda", u"Derecha", u"Start", u"Back"},
     {u"Elige el teclado o los mandos.", u"A: cambiar.",
      u"Pulsa la nueva tecla o bot\u00f3n. El otro dispositivo cancela."},
     {u"Una tecla...", u"Un bot\u00f3n..."}, {u"Confirmar", u"Cancelar"}},
};

/* The messages this screen adds after PC SETTINGS': the Controller page's
   row, then its devices, the rows' labels, the help lines, the listening
   row, the bubbles' letters and plus, the same in every language, and the
   keyboard's menu keys' rows. */
enum {
    MSG_REBIND = 0, MSG_REBIND_HELP, MSG_DEVICES,
    MSG_LABELS = MSG_DEVICES + 3, MSG_HELPS = MSG_LABELS + LABELS,
    MSG_PRESS = MSG_HELPS + 3, MSG_LETTERS = MSG_PRESS + 2, MSG_PLUS = MSG_LETTERS + 3, MSG_MENU = MSG_PLUS + 1,
    MSG_COUNT = MSG_MENU + RECOMP_INPUT_MENU_COUNT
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
static uint32_t glyph_names;       /* guest UTF-16, NAME_CHARS per visible row: what presses it */
static uint32_t sprite_descriptor; /* guest scratch for the sprite draw */
static unsigned scroll;            /* the binding list's item on the top row */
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
    glyph_names = recomp_runner_alloc(2u * NAME_CHARS * VISIBLE, 4u);
    sprite_descriptor = recomp_runner_alloc(0x20u, 4u);
    recomp_rebind_art_install();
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
        for (unsigned i = 0u; i < LABELS; ++i) texts[l][m++] = t->labels[i];
        for (unsigned i = 0u; i < 3u; ++i) texts[l][m++] = t->helps[i];
        for (unsigned i = 0u; i < 2u; ++i) texts[l][m++] = t->press[i];
        texts[l][m++] = u"F";
        texts[l][m++] = u"P";
        texts[l][m++] = u"K";
        texts[l][m++] = u"+";
        for (unsigned i = 0u; i < RECOMP_INPUT_MENU_COUNT; ++i) texts[l][m++] = t->menu[i];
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

/* The binding list: the eight plates' buttons, then the d-pad, Start and
   Back, then Default. */
static const uint8_t ITEM_BINDINGS[BINDINGS] = {
    RECOMP_INPUT_BIND_A, RECOMP_INPUT_BIND_B, RECOMP_INPUT_BIND_X, RECOMP_INPUT_BIND_Y,
    RECOMP_INPUT_BIND_WHITE, RECOMP_INPUT_BIND_BLACK, RECOMP_INPUT_BIND_LTRIG, RECOMP_INPUT_BIND_RTRIG,
    RECOMP_INPUT_BIND_UP, RECOMP_INPUT_BIND_DOWN, RECOMP_INPUT_BIND_LEFT, RECOMP_INPUT_BIND_RIGHT,
    RECOMP_INPUT_BIND_START, RECOMP_INPUT_BIND_BACK,
};

/* The keyboard's list starts with its menu keys' rows, Confirm and Cancel;
   a pad's menu buttons stay A and B. */
static unsigned menu_items(unsigned device) { return device == 0u ? RECOMP_INPUT_MENU_COUNT : 0u; }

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

static uint32_t bits(float f) { uint32_t b; memcpy(&b, &f, 4u); return b; }
static float real(uint32_t b) { float f; memcpy(&f, &b, 4u); return f; }

static void draw_text(uint32_t text, float x, float y, unsigned layer, uint32_t fade, uint32_t brightness,
    uint32_t align, uint32_t scale)
{
    const uint32_t args[8] = {text, (uint32_t)lrintf(x), (uint32_t)lrintf(y), layer, fade, brightness, align, scale};
    kernel_call_lifted(sub_000978E0, args, 8u);
}

static uint32_t game_text(uint32_t number)
{
    const uint32_t message[2] = {number, 0xffu};
    return kernel_call_lifted(sub_0006A3E0, message, 2u);
}

/* What a plate's pad button does in the shown device's profile, as the
   game's action number: 0 F, 1 P, 2 K, 3 F+P, 4 F+K, 5 P+K, 6 F+P+K and
   7 not used, each with its text in ACTION_TEXTS; NO_ACTION without a
   profile. Its Free Settings draw reads the same slots: A..Y at 7..4,
   White/Black at 2/3, and L/R at 1/0. */
enum { NO_ACTION = 8 };
static unsigned plate_action(unsigned row, unsigned device)
{
    static const uint8_t ENTRY_OF_ROW[PLATES] = {7, 6, 5, 4, 2, 3, 1, 0};
    static const uint8_t ACTION_OF_CODE[8] = {7, 0, 1, 3, 2, 4, 5, 6}; /* code 0 -> 7: not used */
    const uint32_t profile = *recomp_memory_u32(PROFILE_POINTER);
    const unsigned slot = device >= 1u && device <= PORTS ? device - 1u
        : device == 0u && host.keyboard_port != NULL ? host.keyboard_port()
        : u16(ACTIVE_SLOT);
    if (profile == 0u || row >= PLATES || slot >= PORTS) return NO_ACTION;
    const unsigned code = u16(profile + PROFILE_MAPPING + PROFILE_SLOT_STEP * slot + 2u * ENTRY_OF_ROW[row]);
    return ACTION_OF_CODE[code < 8u ? code : 0u];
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
            scroll = 0u;
        }
    } else if (u16(DEPTH) == PLATE_DEPTH && !host.listening()) {
        const uint32_t cursor = CURSORS + 2u * PLATE_DEPTH;
        const unsigned first = menu_items(live_chosen()), total = first + ITEMS;
        if (u16(cursor) >= total) set_u16(cursor, 0u);
        const uint32_t navigate[2] = {cursor, total};
        kernel_call_lifted(sub_0011B8D0, navigate, 2u);
        /* The rows follow the cursor, wrapping with it. */
        const unsigned item = u16(cursor);
        if (item < scroll) scroll = item;
        else if (item >= scroll + VISIBLE) scroll = item - (VISIBLE - 1u);
        if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
            set_u16(DEPTH, DEVICE_DEPTH);
            set_u16(PAGE, DEVICE_PAGE);
        } else if ((call1(sub_0011BDA0, 1u) & 0xffu) != 0u) {
            if (item < first) host.listen(RECOMP_REBIND_MENU + item, live_chosen());
            else if (item - first == DEFAULT_ITEM) host.reset(live_chosen());
            else host.listen(ITEM_BINDINGS[item - first], live_chosen());
        }
    }
    kernel_return_caller_cleanup(1u);
}

/* ---- Button Config, the rows ------------------------------------------ */

enum { WHITE = 0xffffffu, SCALE_ONE = 0x3f800000u, TEXT_SCALE = 0x3f59999au, SMALL_SCALE = 0x3f19999au };

/* One sprite through the game's draw (0xb1060), queued as 0x97790 queues
   them but with flips and a tint. Layer 1 draws in front of 3. */
static void draw_sprite(uint32_t id, float x, float y, unsigned layer, float alpha, uint32_t rgb, float sx, float sy,
    uint32_t flips)
{
    const uint32_t d = sprite_descriptor;
    memset(recomp_memory(d, 0x20u), 0, 0x20u);
    set_u16(d, 0x20u);
    set_u16(d + 2u, 0x101u);
    set_u32(d + 4u, id);
    set_u16(d + 0xcu, (uint16_t)(int16_t)lrintf(x * 16.0f));
    set_u16(d + 0xeu, (uint16_t)(int16_t)lrintf(y * 16.0f));
    set_u32(d + 0x10u, layer | 0x10000000u | flips);
    set_u32(d + 0x14u, bits(sx));
    set_u32(d + 0x18u, bits(sy));
    const float a = alpha < 0.0f ? 0.0f : alpha > 1.0f ? 1.0f : alpha;
    set_u32(d + 0x1cu, (uint32_t)lrintf(a * 255.0f) << 24 | (rgb & WHITE));
    kernel_call_lifted(sub_000B1060, &d, 1u);
}

static void draw_art(unsigned art, float x, float y, unsigned layer, float alpha, uint32_t rgb, float sx, uint32_t flips)
{
    draw_sprite(recomp_rebind_art_sprite(art), x, y, layer, alpha, rgb, sx, 1.0f, flips);
}

/* A row's plate, cut from the game's: its round dark end, the dark
   stretched under the bubbles, the grey bar for the action, and a dark box
   ending in the round end turned round, for what presses the button. */
static void draw_plate(float y, float alpha)
{
    draw_art(REBIND_ART_PLATE_CAP, ROW_LEFT, y, 3u, alpha, WHITE, 1.0f, 0u);
    draw_art(REBIND_ART_PLATE_DARK, ROW_LEFT + 24, y, 3u, alpha, WHITE, (ICONS_END - ROW_LEFT - 24) / 8.0f, 0u);
    draw_art(REBIND_ART_PLATE_BAR, ICONS_END, y, 3u, alpha, WHITE, (BAR_END - ICONS_END) / 128.0f, 0u);
    draw_art(REBIND_ART_PLATE_EDGE, BAR_END, y, 3u, alpha, WHITE, 1.0f, 0u);
    draw_art(REBIND_ART_PLATE_DARK, BAR_END + 7, y, 3u, alpha, WHITE, (ROW_RIGHT - 24 - BAR_END - 7) / 8.0f, 0u);
    draw_art(REBIND_ART_PLATE_CAP, ROW_RIGHT - 24, y, 3u, alpha, WHITE, 1.0f, FLIP_X);
}

/* An action's F, P and K bubbles, joined by plus signs, on the plate's dark end. */
static void draw_bubbles(unsigned action, float y, float alpha)
{
    static const uint8_t PRESSES[8] = {1, 2, 4, 3, 5, 6, 7, 0}; /* F 1, P 2, K 4 */
    static const uint32_t TINTS[3] = {0x3c78ffu, 0xffcc22u, 0xff3a3au};
    enum { SIZE = 19, PLUS = 9 };
    float x = ROW_LEFT + 9;
    bool first = true;
    for (unsigned i = 0u; i < 3u; ++i) {
        if ((PRESSES[action] & 1u << i) == 0u) continue;
        if (!first) {
            draw_text(text_for(MSG_PLUS), x + PLUS / 2.0f, y + 9, 1u, bits(alpha), SCALE_ONE, 1u, SMALL_SCALE);
            x += PLUS;
        }
        draw_sprite(recomp_rebind_art_sprite(REBIND_ART_BUBBLE), x, y + (ROW_H - SIZE) / 2.0f, 2u, alpha, TINTS[i],
            SIZE / 24.0f, SIZE / 24.0f, 0u);
        draw_text(text_for(MSG_LETTERS + i), x + SIZE / 2.0f, y + 9, 1u, bits(alpha), SCALE_ONE, 1u, SMALL_SCALE);
        x += SIZE;
        first = false;
    }
}

/* A d-pad arrow: Up, Down, Left or Right, from the up and right pieces. */
static void draw_arrow(unsigned direction, float x, float y, unsigned layer, float alpha, uint32_t rgb, float scale)
{
    static const struct { uint8_t art; uint32_t flips; } ARROWS[4] = {
        {REBIND_ART_ARROW_UP, 0u}, {REBIND_ART_ARROW_UP, FLIP_Y}, {REBIND_ART_ARROW_RIGHT, FLIP_X}, {REBIND_ART_ARROW_RIGHT, 0u}};
    draw_sprite(recomp_rebind_art_sprite(ARROWS[direction].art), x - 12.0f * scale, y - 12.0f * scale, layer, alpha, rgb,
        scale, scale, ARROWS[direction].flips);
}

/* A keycap as wide as its label, centred at x but kept inside the plate. */
static float draw_keycap(float x, float y, unsigned chars, float alpha)
{
    const float width = chars * 7.0f + 12.0f < 24.0f ? 24.0f : chars * 7.0f + 12.0f;
    if (x + width / 2.0f > ROW_RIGHT - 3) x = ROW_RIGHT - 3 - width / 2.0f;
    const float left = x - width / 2.0f;
    draw_art(REBIND_ART_KEY_LEFT, left, y + 3, 2u, alpha, WHITE, 1.0f, 0u);
    draw_art(REBIND_ART_KEY_MIDDLE, left + 8, y + 3, 2u, alpha, WHITE, (width - 16.0f) / 8.0f, 0u);
    draw_art(REBIND_ART_KEY_RIGHT, left + width - 8, y + 3, 2u, alpha, WHITE, 1.0f, 0u);
    return x;
}

static bool same(const char *a, const char *b) { return strcmp(a, b) == 0; }

/* What presses a row's button, in the plate's dark box: an Xbox pad's A, B,
   X or Y as the game's own icon, a PlayStation pad's face buttons as its
   symbols on a dark ball, a d-pad direction or arrow key as an arrow on a
   keycap, and anything else - every other key or pad button - as its name
   on a keycap. */
static void draw_glyph(unsigned row, unsigned binding, unsigned device, float y, float alpha)
{
    static const char *const FACES[4] = {"A", "B", "X", "Y"};
    static const char *const SYMBOLS[4] = {"Cross", "Circle", "Square", "Triangle"};
    static const uint32_t SYMBOL_TINTS[4] = {0x7cb2ffu, 0xff6464u, 0xff8ad8u, 0x40e0b0u};
    static const char *const DIRECTIONS[4] = {"Up", "Down", "Left", "Right"};
    const char *label = host.label != NULL ? host.label(binding, device) : host.bound(binding, device);
    if (label == NULL) label = "-";
    for (unsigned i = 0u; device != 0u && i < 4u; ++i) {
        if (same(label, FACES[i])) {
            draw_sprite(SPRITE_ICONS + i, GLYPH_X - 12.5f, y + 1.5f, 2u, alpha, WHITE, 1.0f, 1.0f, 0u);
            return;
        }
        if (same(label, SYMBOLS[i])) {
            draw_sprite(recomp_rebind_art_sprite(REBIND_ART_BUBBLE), GLYPH_X - 12, y + 3, 2u, alpha, 0x2a2a2au, 1.0f, 1.0f, 0u);
            draw_sprite(recomp_rebind_art_sprite(REBIND_ART_CROSS + i), GLYPH_X - 12, y + 3, 1u, alpha, SYMBOL_TINTS[i],
                1.0f, 1.0f, 0u);
            return;
        }
    }
    for (unsigned i = 0u; i < 4u; ++i)
        if (same(label, DIRECTIONS[i])) {
            draw_arrow(i, draw_keycap(GLYPH_X, y, 1u, alpha), y + 14, 1u, alpha, 0x202020u, 0.6f);
            return;
        }
    const uint32_t text = glyph_names + 2u * NAME_CHARS * row;
    unsigned n = 0u;
    for (; label[n] != '\0' && n + 1u < NAME_CHARS; ++n) set_u16(text + 2u * n, (uint8_t)label[n]);
    set_u16(text + 2u * n, 0u);
    const float x = draw_keycap(GLYPH_X, y, n, alpha);
    draw_text(text, x, y + 9, 1u, bits(alpha), 0u, 1u, SMALL_SCALE); /* brightness 0: dark on the light key */
}

/* A rounded bar from the art's three slices, height tall. */
static void draw_bar(float top, float height, float alpha, uint32_t rgb, unsigned layer)
{
    draw_art(REBIND_ART_BAR_TOP, SCROLL_X, top, layer, alpha, rgb, 1.0f, 0u);
    draw_sprite(recomp_rebind_art_sprite(REBIND_ART_BAR_MIDDLE), SCROLL_X, top + 4, layer, alpha, rgb, 1.0f,
        (height - 8.0f) / 16.0f, 0u);
    draw_art(REBIND_ART_BAR_BOTTOM, SCROLL_X, top + height - 4, layer, alpha, rgb, 1.0f, 0u);
}

/* The visible rows of the shown device's list: on the device page its top,
   dim; on the plates page from the scroll, the cursor's row bright and
   dotted as Free Settings marks its plates. */
static void draw_rows(float alpha)
{
    const unsigned device = shown_device();
    if (device == NO_DEVICE) return;
    const bool plates = u16(PAGE) == PLATE_PAGE;
    const unsigned first = menu_items(device), total = first + ITEMS;
    const unsigned top = plates ? scroll : 0u, cursor = plates ? u16(CURSORS + 2u * PLATE_DEPTH) : total;
    const uint32_t dim = *recomp_memory_u32(DIM);
    const float centre = (ICONS_END + BAR_END) / 2.0f;
    for (unsigned row = 0u; row < VISIBLE; ++row) {
        const unsigned shown = top + row, item = shown - first; /* item: past the menu keys */
        const float y = ROW_TOP + ROW_STEP * row;
        const bool here = shown == cursor;
        draw_plate(y, alpha);
        if (plates) draw_sprite(here ? SPRITE_DOT : SPRITE_DOT_OFF, ROW_LEFT - 11, y + 11, 1u, alpha, WHITE, 1.0f, 1.0f, 0u);
        uint32_t text = 0u;
        const unsigned binding = shown < first ? RECOMP_REBIND_MENU + shown : item < BINDINGS ? ITEM_BINDINGS[item] : 0u;
        if (shown < first) {
            text = text_for(MSG_MENU + shown);
        } else if (item == DEFAULT_ITEM) {
            text = game_text(DEFAULT_TEXT);
        } else if (item < PLATES) {
            const unsigned action = plate_action(item, device);
            if (action != NO_ACTION) {
                draw_bubbles(action, y, alpha);
                text = game_text(u16(ACTION_TEXTS + 2u * action));
            }
        } else {
            if (item < PLATES + 4u) draw_arrow(item - PLATES, ROW_LEFT + 22, y + ROW_H / 2.0f, 2u, alpha, WHITE, 0.9f);
            text = text_for(MSG_LABELS + item - PLATES);
        }
        if (here && host.listening()) text = text_for(MSG_PRESS + (device > 0u));
        else if (shown < first || item != DEFAULT_ITEM) draw_glyph(row, binding, device, y, alpha);
        if (text != 0u) draw_text(text, centre, y + 11, 2u, bits(alpha), here ? SCALE_ONE : dim, 1u, TEXT_SCALE);
    }
    draw_bar(ROW_TOP, SCROLL_H, alpha * 0.8f, 0x404040u, 3u);
    const float thumb = SCROLL_H * (float)VISIBLE / total;
    draw_bar(ROW_TOP + (SCROLL_H - thumb) * top / (total - VISIBLE), thumb, alpha, WHITE, 2u);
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
    const float alpha = real(*recomp_memory_u32(kernel_arg(1u) + 0x10u)); /* before the call, whose return moves the stack kernel_arg reads */
    drawing_config = rebinding;
    sub_00096720();
    drawing_config = false;
    if (rebinding) draw_rows(alpha);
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
            draw_text(device_label(device, row), LIST_X, LIST_Y + LIST_STEP * row, 3u, kernel_arg(5u), kernel_arg(6u), 1u,
                TEXT_SCALE);
    }
    kernel_return_caller_cleanup(0u);
}

/* 0x978e0: the game's plate texts give way to the rows. */
static void config_text(void)
{
    if (drawing_config && kernel_arg(2u) == PLATE_X) kernel_return_caller_cleanup(0u);
    else sub_000978E0();
}

/* 0x97790: the game's plates, icons and value arrows give way to the rows,
   and the pad picture moves under the device list, smaller. */
static void config_sprite(void)
{
    const uint32_t id = kernel_arg(1u);
    if (drawing_config && id >= PICTURE_FIRST && id <= PICTURE_LAST) {
        static const float SCALE = 0.55f;
        const float width = id <= 0x019a001au ? 231.0f : id < PICTURE_LAST ? 212.0f : 256.0f;
        const float sx = real(kernel_arg(6u)), sy = real(kernel_arg(7u));
        const bool lower = id == 0x019a001au || id == 0x019a001cu || id == 0x019a001eu; /* the pad's top, below its face */
        set_arg(2u, (uint32_t)lrintf(LIST_X - width * sx * SCALE / 2.0f));
        set_arg(3u, (uint32_t)lrintf(PICTURE_TOP + (lower ? ((int32_t)kernel_arg(3u) - PICTURE_Y) * SCALE : 0.0f)));
        set_arg(6u, bits(sx * SCALE));
        set_arg(7u, bits(sy * SCALE));
    } else if (drawing_config && id >= SPRITE_PLATE &&
               (id < SPRITE_ICONS_END || id == SPRITE_ARROW_LEFT || id == SPRITE_ARROW_RIGHT)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    sub_00097790();
}

static void config_line(void)
{
    if (drawing_config) kernel_return_caller_cleanup(0u);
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
