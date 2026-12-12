/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "input_bindings.h"
#include "input_keyboard_win32.h"
#include "input_pulse_source.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static SRWLOCK bindings_lock = SRWLOCK_INIT;
#define lock_bindings() AcquireSRWLockExclusive(&bindings_lock)
#define unlock_bindings() ReleaseSRWLockExclusive(&bindings_lock)
#else
#include <pthread.h>
static pthread_mutex_t bindings_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock_bindings() pthread_mutex_lock(&bindings_lock)
#define unlock_bindings() pthread_mutex_unlock(&bindings_lock)
#endif

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(RECOMP_INPUT_PAD_SOURCE_COUNT <= 32, "pad source mask fits in uint32_t");

enum {
    XBOX_DPAD_UP = 0x0001u, XBOX_DPAD_DOWN = 0x0002u, XBOX_DPAD_LEFT = 0x0004u, XBOX_DPAD_RIGHT = 0x0008u,
    XBOX_START = 0x0010u, XBOX_BACK = 0x0020u,
    KEY_BACK = 0x08, KEY_RETURN = 0x0d, KEY_LEFT = 0x25, KEY_UP = 0x26, KEY_RIGHT = 0x27, KEY_DOWN = 0x28,
};

/* Host pad source names as private/controller.json spells them, in any case.
   SDL names face buttons by position, so Cross/Circle/Square/Triangle are
   A/B/X/Y in that file; on screen PlayStation pads use their own names. */
static const char *const pad_source_names[RECOMP_INPUT_PAD_SOURCE_COUNT] = {
    [RECOMP_INPUT_PAD_SOURCE_A] = "A", [RECOMP_INPUT_PAD_SOURCE_B] = "B",
    [RECOMP_INPUT_PAD_SOURCE_X] = "X", [RECOMP_INPUT_PAD_SOURCE_Y] = "Y",
    [RECOMP_INPUT_PAD_SOURCE_BACK] = "Back", [RECOMP_INPUT_PAD_SOURCE_START] = "Start",
    [RECOMP_INPUT_PAD_SOURCE_LB] = "LB", [RECOMP_INPUT_PAD_SOURCE_RB] = "RB",
    [RECOMP_INPUT_PAD_SOURCE_LT] = "LT", [RECOMP_INPUT_PAD_SOURCE_RT] = "RT",
    [RECOMP_INPUT_PAD_SOURCE_LS] = "LS", [RECOMP_INPUT_PAD_SOURCE_RS] = "RS",
    [RECOMP_INPUT_PAD_SOURCE_UP] = "Up", [RECOMP_INPUT_PAD_SOURCE_DOWN] = "Down",
    [RECOMP_INPUT_PAD_SOURCE_LEFT] = "Left", [RECOMP_INPUT_PAD_SOURCE_RIGHT] = "Right",
    [RECOMP_INPUT_PAD_SOURCE_MISC] = "Misc", [RECOMP_INPUT_PAD_SOURCE_P1] = "P1",
    [RECOMP_INPUT_PAD_SOURCE_P2] = "P2", [RECOMP_INPUT_PAD_SOURCE_P3] = "P3",
    [RECOMP_INPUT_PAD_SOURCE_P4] = "P4", [RECOMP_INPUT_PAD_SOURCE_TOUCHPAD] = "Touchpad",
};

/* Keys a binding can take, named as private/keyboard.json spells them, in
   any case. F10 is a Windows system key and F11 toggles fullscreen, so neither
   is here. */
static const struct { uint8_t key; const char *name; } named_keys[] = {
    {0x08, "Backspace"}, {0x09, "Tab"}, {0x0d, "Enter"}, {0x10, "Shift"}, {0x11, "Ctrl"}, {0x1b, "Esc"},
    {0x20, "Space"}, {0x25, "Left"}, {0x26, "Up"}, {0x27, "Right"}, {0x28, "Down"},
    {0x70, "F1"}, {0x71, "F2"}, {0x72, "F3"}, {0x73, "F4"}, {0x74, "F5"}, {0x75, "F6"}, {0x76, "F7"},
    {0x77, "F8"}, {0x78, "F9"}, {0x7b, "F12"},
};
static const char alnum_names[36][2] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "A", "B", "C",
    "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X",
    "Y", "Z"};

static const struct {
    const char *name;
    uint16_t button;
    int analog;
    int defaults[2]; /* [0] keyboard VK, [1] host pad source */
} binding_specs[RECOMP_INPUT_BIND_COUNT] = {
    {"up", XBOX_DPAD_UP, -1, {KEY_UP, RECOMP_INPUT_PAD_SOURCE_UP}},
    {"down", XBOX_DPAD_DOWN, -1, {KEY_DOWN, RECOMP_INPUT_PAD_SOURCE_DOWN}},
    {"left", XBOX_DPAD_LEFT, -1, {KEY_LEFT, RECOMP_INPUT_PAD_SOURCE_LEFT}},
    {"right", XBOX_DPAD_RIGHT, -1, {KEY_RIGHT, RECOMP_INPUT_PAD_SOURCE_RIGHT}},
    {"start", XBOX_START, -1, {KEY_RETURN, RECOMP_INPUT_PAD_SOURCE_START}},
    {"back", XBOX_BACK, -1, {KEY_BACK, RECOMP_INPUT_PAD_SOURCE_BACK}},
    {"a", 0, RECOMP_INPUT_ANALOG_A, {'Z', RECOMP_INPUT_PAD_SOURCE_A}},
    {"b", 0, RECOMP_INPUT_ANALOG_B, {'X', RECOMP_INPUT_PAD_SOURCE_B}},
    {"x", 0, RECOMP_INPUT_ANALOG_X, {'A', RECOMP_INPUT_PAD_SOURCE_X}},
    {"y", 0, RECOMP_INPUT_ANALOG_Y, {'S', RECOMP_INPUT_PAD_SOURCE_Y}},
    /* White sits left of Black on the Xbox pad, as Q is left of W. */
    {"white", 0, RECOMP_INPUT_ANALOG_WHITE, {'Q', RECOMP_INPUT_PAD_SOURCE_LB}},
    {"black", 0, RECOMP_INPUT_ANALOG_BLACK, {'W', RECOMP_INPUT_PAD_SOURCE_RB}},
    {"ltrig", 0, RECOMP_INPUT_ANALOG_LTRIG, {'E', RECOMP_INPUT_PAD_SOURCE_LT}},
    {"rtrig", 0, RECOMP_INPUT_ANALOG_RTRIG, {'R', RECOMP_INPUT_PAD_SOURCE_RT}},
};

/* The keyboard's menu keys, Z and X as A's and B's, and the bindings they
   stand in for outside fights. */
static const char *const menu_names[RECOMP_INPUT_MENU_COUNT] = {"confirm", "cancel"};
static const int menu_defaults[RECOMP_INPUT_MENU_COUNT] = {'Z', 'X'};
static const unsigned menu_bindings[RECOMP_INPUT_MENU_COUNT] = {RECOMP_INPUT_BIND_A, RECOMP_INPUT_BIND_B};
static int menu_keys[RECOMP_INPUT_MENU_COUNT] = {'Z', 'X'};

/* Shared keyboard (0) and controller (1) sets, plus per-model controller sets
   in the same flat int[RECOMP_INPUT_BIND_COUNT] layout. */
static int shared_sources[2][RECOMP_INPUT_BIND_COUNT];
typedef struct { char id[RECOMP_INPUT_PAD_ID_MAX]; int source[RECOMP_INPUT_BIND_COUNT]; } PadSet;
static PadSet **pad_sets; /* each set stays put, so pointers survive later models */
static unsigned pad_set_count, pad_set_capacity;

static void ensure_loaded(void)
{
    lock_bindings();
    static bool loaded;
    if (!loaded) {
        loaded = true;
        for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
            shared_sources[0][i] = binding_specs[i].defaults[0];
            shared_sources[1][i] = binding_specs[i].defaults[1];
        }
    }
    unlock_bindings();
}

const char *recomp_input_host_source_name(bool pad, int source)
{
    if (pad) return source >= 0 && source < RECOMP_INPUT_PAD_SOURCE_COUNT ? pad_source_names[source] : NULL;
    if (source >= 'A' && source <= 'Z') return alnum_names[source - 'A' + 10];
    if (source >= '0' && source <= '9') return alnum_names[source - '0'];
    for (size_t i = 0; i < sizeof named_keys / sizeof named_keys[0]; ++i)
        if (named_keys[i].key == source) return named_keys[i].name;
    return NULL;
}

static const char *playstation_source_name(RecompInputPadFamily family, int source)
{
    switch (source) {
    case RECOMP_INPUT_PAD_SOURCE_A: return "Cross";
    case RECOMP_INPUT_PAD_SOURCE_B: return "Circle";
    case RECOMP_INPUT_PAD_SOURCE_X: return "Square";
    case RECOMP_INPUT_PAD_SOURCE_Y: return "Triangle";
    case RECOMP_INPUT_PAD_SOURCE_BACK:
        switch (family) {
        case RECOMP_INPUT_PAD_FAMILY_PS3: return "Select";
        case RECOMP_INPUT_PAD_FAMILY_PS4: return "Share";
        case RECOMP_INPUT_PAD_FAMILY_PS5: return "Create";
        default: return pad_source_names[RECOMP_INPUT_PAD_SOURCE_BACK];
        }
    case RECOMP_INPUT_PAD_SOURCE_START:
        return family == RECOMP_INPUT_PAD_FAMILY_PS3 ? "Start" : "Options";
    case RECOMP_INPUT_PAD_SOURCE_LB: return "L1";
    case RECOMP_INPUT_PAD_SOURCE_RB: return "R1";
    case RECOMP_INPUT_PAD_SOURCE_LT: return "L2";
    case RECOMP_INPUT_PAD_SOURCE_RT: return "R2";
    case RECOMP_INPUT_PAD_SOURCE_LS: return "L3";
    case RECOMP_INPUT_PAD_SOURCE_RS: return "R3";
    default: return recomp_input_host_source_name(true, source);
    }
}

const char *recomp_input_bindings_source_label(RecompInputPadFamily family, bool pad, int source)
{
    if (pad && family != RECOMP_INPUT_PAD_FAMILY_XBOX) return playstation_source_name(family, source);
    return recomp_input_host_source_name(pad, source);
}

int recomp_input_bindings_default_pad_source(unsigned binding)
{
    return binding < RECOMP_INPUT_BIND_COUNT ? binding_specs[binding].defaults[1] : -1;
}

int recomp_input_host_source(bool pad, const char *name)
{
    const int count = pad ? RECOMP_INPUT_PAD_SOURCE_COUNT : RECOMP_INPUT_KEY_COUNT;
    for (int source = 0; name != NULL && source < count; ++source) {
        const char *known = recomp_input_host_source_name(pad, source);
        size_t i = 0;
        while (known != NULL && known[i] != '\0' &&
               tolower((unsigned char)known[i]) == tolower((unsigned char)name[i])) ++i;
        if (known != NULL && known[i] == '\0' && name[i] == '\0') return source;
    }
    return -1;
}

/* Helpers below require bindings_lock held. */
static int *find_pad_set(const char *id)
{
    for (unsigned i = 0u; i < pad_set_count; ++i)
        if (strcmp(pad_sets[i]->id, id) == 0) return pad_sets[i]->source;
    return NULL;
}

static int *own_pad_set(const char *id)
{
    if (id == NULL || id[0] == '\0' || strlen(id) >= RECOMP_INPUT_PAD_ID_MAX) return NULL;
    int *set = find_pad_set(id);
    if (set != NULL) return set;
    if (pad_set_count == pad_set_capacity) {
        PadSet **grown = realloc(pad_sets, (pad_set_capacity + 8u) * sizeof *grown);
        if (grown == NULL) return NULL;
        pad_sets = grown;
        pad_set_capacity += 8u;
    }
    PadSet *added = calloc(1u, sizeof *added);
    if (added == NULL) return NULL;
    strcpy(added->id, id);
    memcpy(added->source, shared_sources[1], sizeof added->source);
    pad_sets[pad_set_count++] = added;
    return added->source;
}

static void load_set(int set[RECOMP_INPUT_BIND_COUNT], const int sources[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (given[i]) set[i] = sources[i];
    /* A source given to one button leaves the button that had it by default. */
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        for (size_t j = 0; j < RECOMP_INPUT_BIND_COUNT; ++j)
            if (!given[i] && given[j] && set[i] == set[j]) set[i] = -1;
}

static void swap_in_set(int set[RECOMP_INPUT_BIND_COUNT], unsigned binding, int source)
{
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (set[i] == source) set[i] = set[binding];
    set[binding] = source;
}

/* Under the lock: the other menu key, if it had key, takes the old one. */
static void set_menu_key(unsigned menu, int key)
{
    for (unsigned m = 0u; m < RECOMP_INPUT_MENU_COUNT; ++m)
        if (menu_keys[m] == key) menu_keys[m] = menu_keys[menu];
    menu_keys[menu] = key;
}

void recomp_input_host_load_bindings(bool pad, const int sources[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    ensure_loaded();
    lock_bindings();
    load_set(shared_sources[pad], sources, given);
    /* A keyboard file from before the menu keys confirmed and cancelled with A's and B's keys. */
    for (unsigned m = 0u; !pad && m < RECOMP_INPUT_MENU_COUNT; ++m)
        if (given[menu_bindings[m]] && sources[menu_bindings[m]] >= 0) set_menu_key(m, sources[menu_bindings[m]]);
    unlock_bindings();
}

int recomp_input_host_pad_bound(unsigned binding, const char *pad_id)
{
    ensure_loaded();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return -1;
    lock_bindings();
    const int *set = pad_id != NULL ? find_pad_set(pad_id) : NULL;
    const int source = set != NULL ? set[binding] : shared_sources[1][binding];
    unlock_bindings();
    return source;
}

bool recomp_input_host_pad_bind(unsigned binding, const char *pad_id, int source)
{
    ensure_loaded();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return false;
    if (source < 0) source = binding_specs[binding].defaults[1];
    bool bound = false;
    lock_bindings();
    int *set = recomp_input_host_source_name(true, source) != NULL ? own_pad_set(pad_id) : NULL;
    if (set != NULL) {
        swap_in_set(set, binding, source);
        bound = true;
    }
    unlock_bindings();
    return bound;
}

void recomp_input_host_pad_reset(const char *pad_id)
{
    lock_bindings();
    for (unsigned i = 0u; pad_id != NULL && i < pad_set_count; ++i) {
        if (strcmp(pad_sets[i]->id, pad_id) != 0) continue;
        free(pad_sets[i]);
        pad_sets[i] = pad_sets[--pad_set_count];
        break;
    }
    unlock_bindings();
}

bool recomp_input_host_pad_load(const char *pad_id, const int sources[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    ensure_loaded();
    lock_bindings();
    int *set = own_pad_set(pad_id);
    if (set != NULL) load_set(set, sources, given);
    unlock_bindings();
    return set != NULL;
}

bool recomp_input_host_pad_set_id(unsigned index, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    lock_bindings();
    const bool found = index < pad_set_count;
    strcpy(id, found ? pad_sets[index]->id : "");
    unlock_bindings();
    return found;
}

const char *recomp_input_host_binding_name(unsigned binding)
{
    return binding < RECOMP_INPUT_BIND_COUNT ? binding_specs[binding].name : NULL;
}

int recomp_input_host_bound(unsigned binding, bool pad)
{
    ensure_loaded();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return -1;
    lock_bindings();
    const int source = shared_sources[pad][binding];
    unlock_bindings();
    return source;
}

void recomp_input_host_bind(unsigned binding, bool pad, int source)
{
    ensure_loaded();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return;
    if (source < 0) source = binding_specs[binding].defaults[pad];
    if (recomp_input_host_source_name(pad, source) == NULL) return;
    lock_bindings();
    swap_in_set(shared_sources[pad], binding, source);
    unlock_bindings();
}

const char *recomp_input_host_menu_name(unsigned menu)
{
    return menu < RECOMP_INPUT_MENU_COUNT ? menu_names[menu] : NULL;
}

int recomp_input_host_menu_key(unsigned menu)
{
    if (menu >= RECOMP_INPUT_MENU_COUNT) return -1;
    lock_bindings();
    const int key = menu_keys[menu];
    unlock_bindings();
    return key;
}

void recomp_input_host_bind_menu_key(unsigned menu, int key)
{
    if (menu >= RECOMP_INPUT_MENU_COUNT) return;
    if (key < 0) key = menu_defaults[menu];
    if (recomp_input_host_source_name(false, key) == NULL) return;
    lock_bindings();
    set_menu_key(menu, key);
    unlock_bindings();
}

static void write_binding(RecompInputGamepad *gamepad, size_t binding, uint8_t value)
{
    if (binding_specs[binding].button != 0u) {
        if (value > RECOMP_INPUT_ANALOG_DOWN) gamepad->buttons |= binding_specs[binding].button;
    } else if (value > gamepad->analog_buttons[binding_specs[binding].analog]) {
        gamepad->analog_buttons[binding_specs[binding].analog] = value;
    }
}

void recomp_input_bindings_apply_pad(
    RecompInputPadTransition *state,
    const char *pad_id,
    bool rebind_active,
    const uint8_t source_values[RECOMP_INPUT_PAD_SOURCE_COUNT],
    RecompInputGamepad *gamepad)
{
    const bool switched = state->initialized && rebind_active != state->rebind_active;
    int custom[RECOMP_INPUT_BIND_COUNT];
    if (rebind_active || switched) {
        ensure_loaded();
        lock_bindings();
        const int *set = pad_id != NULL && pad_id[0] != '\0' ? find_pad_set(pad_id) : NULL;
        memcpy(custom, set != NULL ? set : shared_sources[1], sizeof custom);
        unlock_bindings();
    }
    state->initialized = true;
    state->rebind_active = rebind_active;
    if (switched) {
        /* Suppress rebound physical sources held across a menu <-> fight switch
           until released, so pausing/unpausing never fires a spurious edge. */
        for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
            if (custom[i] == binding_specs[i].defaults[1]) continue;
            const int changed[2] = {binding_specs[i].defaults[1], custom[i]};
            for (int k = 0; k < 2; ++k) {
                const int s = changed[k];
                if (s >= 0 && s < RECOMP_INPUT_PAD_SOURCE_COUNT &&
                    source_values[s] > RECOMP_INPUT_ANALOG_DOWN)
                    state->masked_sources |= 1u << s;
            }
        }
    }
    if (state->masked_sources != 0u) {
        for (int s = 0; s < RECOMP_INPUT_PAD_SOURCE_COUNT; ++s)
            if (source_values[s] <= RECOMP_INPUT_ANALOG_DOWN)
                state->masked_sources &= ~(1u << s);
    }
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
        const int s = rebind_active ? custom[i] : binding_specs[i].defaults[1];
        if (s < 0 || s >= RECOMP_INPUT_PAD_SOURCE_COUNT) continue;
        if ((state->masked_sources & (1u << s)) != 0u) continue;
        write_binding(gamepad, i, source_values[s]);
    }
}

/* Only where the keyboard is sampled: the fight state of the last sample, and
   the keys held as it changed, which press nothing until released. */
static bool keyboard_known, keyboard_in_fight, keyboard_held_over[RECOMP_INPUT_KEY_COUNT];

void recomp_input_bindings_apply_keyboard(
    bool (*is_pressed)(int key),
    bool in_fight,
    RecompInputGamepad *gamepad)
{
    int sources[RECOMP_INPUT_BIND_COUNT], menus[RECOMP_INPUT_MENU_COUNT];
    ensure_loaded();
    lock_bindings();
    memcpy(sources, shared_sources[0], sizeof sources);
    memcpy(menus, menu_keys, sizeof menus);
    unlock_bindings();
    const bool switched = keyboard_known && in_fight != keyboard_in_fight;
    for (unsigned m = 0u; m < RECOMP_INPUT_MENU_COUNT; ++m) {
        const int keys[2] = {menus[m], sources[menu_bindings[m]]};
        if (switched && keys[0] != keys[1])
            for (unsigned k = 0u; k < 2u; ++k)
                if (keys[k] >= 0 && keys[k] < RECOMP_INPUT_KEY_COUNT) keyboard_held_over[keys[k]] = is_pressed(keys[k]);
        if (!in_fight) sources[menu_bindings[m]] = menus[m]; /* outside fights the menu keys press A and B */
    }
    keyboard_known = true;
    keyboard_in_fight = in_fight;
    for (int key = 0; key < RECOMP_INPUT_KEY_COUNT; ++key)
        if (keyboard_held_over[key]) keyboard_held_over[key] = is_pressed(key);
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (sources[i] >= 0 && sources[i] < RECOMP_INPUT_KEY_COUNT && !keyboard_held_over[sources[i]] &&
            is_pressed(sources[i]))
            write_binding(gamepad, i, 0xffu);
}

bool recomp_input_bindings_key_bound(int vk)
{
    if (vk < 0) return false;
    ensure_loaded();
    bool bound = false;
    lock_bindings();
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
        if (shared_sources[0][i] == vk) {
            bound = true;
            break;
        }
    }
    for (unsigned m = 0u; m < RECOMP_INPUT_MENU_COUNT; ++m) bound = bound || menu_keys[m] == vk;
    unlock_bindings();
    return bound;
}
