#include "input_host_win32.h"
#include "input_pulse_source.h"
#include "input_keyboard_win32.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <SDL3/SDL.h>

#include <ctype.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* The game thread reads binding names and sources while the sampler rebinds. */
#ifdef _WIN32
static SRWLOCK bindings_lock = SRWLOCK_INIT;
#define lock_bindings() AcquireSRWLockExclusive(&bindings_lock)
#define unlock_bindings() ReleaseSRWLockExclusive(&bindings_lock)
#else
#include <pthread.h>
static pthread_mutex_t bindings_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock_bindings() pthread_mutex_lock(&bindings_lock)
#define unlock_bindings() pthread_mutex_unlock(&bindings_lock)
#endif

enum {
    XBOX_DPAD_UP = 0x0001u,
    XBOX_DPAD_DOWN = 0x0002u,
    XBOX_DPAD_LEFT = 0x0004u,
    XBOX_DPAD_RIGHT = 0x0008u,
    XBOX_START = 0x0010u,
    XBOX_BACK = 0x0020u,
    XBOX_LEFT_THUMB = 0x0040u,
    XBOX_RIGHT_THUMB = 0x0080u,
    /* The game resends motors every frame; a stalled game stops rumbling. */
    RUMBLE_DURATION_MS = 1000u,
};

static SDL_Gamepad *pads[RECOMP_INPUT_PORT_COUNT];
static uint8_t keyboard[RECOMP_INPUT_KEY_COUNT];
static uint32_t keyboard_port;
static bool last_input_keyboard;
static uint32_t keyboard_snapshot_port;
static uint32_t keyboard_snapshot_generation;
static uint8_t keyboard_snapshot_seen;
static bool keyboard_last_focused;

#ifdef _WIN32
static bool pressed(int key)
{
    return keyboard[key] || (GetAsyncKeyState(key) & 0x8000) != 0;
}

static bool focused(void)
{
    DWORD foreground_process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground_process);
    return foreground_process == GetCurrentProcessId();
}

static unsigned long long tick_ms(void)
{
    return GetTickCount64();
}
#else
/* Virtual-key codes the keyboard model is indexed by; the SDL_GPU presenter
   forwards SDL key events under these codes. */
enum {
    VK_BACK = 0x08, VK_RETURN = 0x0d, VK_SHIFT = 0x10, VK_CONTROL = 0x11, VK_MENU = 0x12,
    VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_F1 = 0x70, VK_F3 = 0x72,
    VK_F4 = 0x73, VK_F5 = 0x74, VK_F12 = 0x7b,
    VK_OEM_PERIOD = 0xbe, VK_OEM_3 = 0xc0, VK_OEM_4 = 0xdb, VK_OEM_5 = 0xdc, VK_OEM_6 = 0xdd, VK_ESCAPE = 0x1b,
};

static bool pressed(int key)
{
    return keyboard[key] != 0u;
}

static bool focused(void)
{
    return SDL_GetKeyboardFocus() != NULL;
}

static unsigned long long tick_ms(void)
{
    return SDL_GetTicks();
}
#endif

static bool trace_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("RECOMP_INPUT_TRACE") != NULL;
    return enabled != 0;
}

/* Host pad buttons a binding can take, named as private/controller.json
   spells them, in any case. SDL names face buttons by position,
   so Cross/Circle/Square/Triangle are A/B/X/Y in that file; on screen a
   PlayStation pad names its own buttons (recomp_input_host_source_label). */
enum {
    PAD_A, PAD_B, PAD_X, PAD_Y, PAD_BACK, PAD_START, PAD_LB, PAD_RB, PAD_LT, PAD_RT, PAD_LS, PAD_RS,
    PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_MISC, PAD_P1, PAD_P2, PAD_P3, PAD_P4, PAD_TOUCHPAD, PAD_SOURCES
};
static const struct { const char *name; int button, axis; } pad_sources[PAD_SOURCES] = {
    [PAD_A] = {"A", SDL_GAMEPAD_BUTTON_SOUTH, -1}, [PAD_B] = {"B", SDL_GAMEPAD_BUTTON_EAST, -1},
    [PAD_X] = {"X", SDL_GAMEPAD_BUTTON_WEST, -1}, [PAD_Y] = {"Y", SDL_GAMEPAD_BUTTON_NORTH, -1},
    [PAD_BACK] = {"Back", SDL_GAMEPAD_BUTTON_BACK, -1}, [PAD_START] = {"Start", SDL_GAMEPAD_BUTTON_START, -1},
    [PAD_LB] = {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1}, [PAD_RB] = {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1},
    [PAD_LT] = {"LT", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER}, [PAD_RT] = {"RT", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    [PAD_LS] = {"LS", SDL_GAMEPAD_BUTTON_LEFT_STICK, -1}, [PAD_RS] = {"RS", SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1},
    [PAD_UP] = {"Up", SDL_GAMEPAD_BUTTON_DPAD_UP, -1}, [PAD_DOWN] = {"Down", SDL_GAMEPAD_BUTTON_DPAD_DOWN, -1},
    [PAD_LEFT] = {"Left", SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1}, [PAD_RIGHT] = {"Right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT, -1},
    [PAD_MISC] = {"Misc", SDL_GAMEPAD_BUTTON_MISC1, -1}, [PAD_P1] = {"P1", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, -1},
    [PAD_P2] = {"P2", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, -1}, [PAD_P3] = {"P3", SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, -1},
    [PAD_P4] = {"P4", SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, -1}, [PAD_TOUCHPAD] = {"Touchpad", SDL_GAMEPAD_BUTTON_TOUCHPAD, -1},
};

/* Keys a binding can take, named as private/keyboard.json spells them, in
   any case. F10 is a Windows system key and F11 toggles
   fullscreen, so neither is here. */
static const struct { uint8_t key; const char *name; } named_keys[] = {
    {0x08, "Backspace"}, {0x09, "Tab"}, {0x0d, "Enter"}, {0x10, "Shift"}, {0x11, "Ctrl"}, {0x1b, "Esc"},
    {0x20, "Space"}, {0x25, "Left"}, {0x26, "Up"}, {0x27, "Right"}, {0x28, "Down"},
    {0x70, "F1"}, {0x71, "F2"}, {0x72, "F3"}, {0x73, "F4"}, {0x74, "F5"}, {0x75, "F6"}, {0x76, "F7"},
    {0x77, "F8"}, {0x78, "F9"}, {0x7b, "F12"},
};
static const char alnum_names[36][2] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "A", "B", "C",
    "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X",
    "Y", "Z"};

/* Each pad button's key for port 0 and host pad button for every port:
   source[0] the key, source[1] the pad button, -1 for none. */
static struct {
    const char *name;
    uint16_t button;
    int analog;
    int defaults[2], source[2];
} bindings[RECOMP_INPUT_BIND_COUNT] = {
    {"up", XBOX_DPAD_UP, -1, {VK_UP, PAD_UP}}, {"down", XBOX_DPAD_DOWN, -1, {VK_DOWN, PAD_DOWN}},
    {"left", XBOX_DPAD_LEFT, -1, {VK_LEFT, PAD_LEFT}}, {"right", XBOX_DPAD_RIGHT, -1, {VK_RIGHT, PAD_RIGHT}},
    {"start", XBOX_START, -1, {VK_RETURN, PAD_START}}, {"back", XBOX_BACK, -1, {VK_BACK, PAD_BACK}},
    {"a", 0, RECOMP_INPUT_ANALOG_A, {'Z', PAD_A}}, {"b", 0, RECOMP_INPUT_ANALOG_B, {'X', PAD_B}},
    {"x", 0, RECOMP_INPUT_ANALOG_X, {'A', PAD_X}}, {"y", 0, RECOMP_INPUT_ANALOG_Y, {'S', PAD_Y}},
    /* White sits left of Black on the Xbox pad, as Q is left of W. */
    {"white", 0, RECOMP_INPUT_ANALOG_WHITE, {'Q', PAD_LB}}, {"black", 0, RECOMP_INPUT_ANALOG_BLACK, {'W', PAD_RB}},
    {"ltrig", 0, RECOMP_INPUT_ANALOG_LTRIG, {'E', PAD_LT}}, {"rtrig", 0, RECOMP_INPUT_ANALOG_RTRIG, {'R', PAD_RT}},
};

/* Each controller model's own pad bindings, which a pad finds by the identity
   it had when it was opened; without one it uses the shared set above. */
typedef struct { char id[RECOMP_INPUT_PAD_ID_MAX]; int source[RECOMP_INPUT_BIND_COUNT]; } PadSet;
static PadSet **pad_sets; /* each set stays put, so a caller's pointer survives a later model */
static unsigned pad_set_count, pad_set_capacity;
static char pad_ids[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_ID_MAX];
/* SDL frees its name string with the pad, so the menus get this copy. */
static char pad_names[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_NAME_MAX];
static bool test_unplugged(void);

/* SDL frees a pad's handle when it closes it, so one thread owns the handles:
   the first that samples, the game's. Only it opens, closes, reads and rumbles
   them; the menus that run there see the pad set change only between samples.
   Another thread gets no input, and the copied names and ids are safe anywhere.
   Only a sample claims them (claim); before one, nothing reads or rumbles. */
static SDL_ThreadID pad_thread;

static bool pad_owner(bool claim)
{
    static bool warned;
    const SDL_ThreadID self = SDL_GetCurrentThreadID();
    lock_bindings();
    if (pad_thread == 0) {
        if (!claim) {
            unlock_bindings();
            return false;
        }
        pad_thread = self;
    }
    const bool owner = pad_thread == self;
    const bool warn = !owner && !warned;
    if (warn) warned = true;
    unlock_bindings();
    if (warn) fprintf(stderr, "recomp input: pads belong to thread %llu; thread %llu gets no input\n",
        (unsigned long long)pad_thread, (unsigned long long)self);
    return owner;
}

const char *recomp_input_host_source_name(bool pad, int source)
{
    if (pad) return source >= 0 && source < PAD_SOURCES ? pad_sources[source].name : NULL;
    if (source >= 'A' && source <= 'Z') return alnum_names[source - 'A' + 10];
    if (source >= '0' && source <= '9') return alnum_names[source - '0'];
    for (size_t i = 0; i < sizeof named_keys / sizeof named_keys[0]; ++i)
        if (named_keys[i].key == source) return named_keys[i].name;
    return NULL;
}

/* The pad the menus speak for: port 0's, else the first connected. */
static SDL_Gamepad *active_pad(void)
{
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port)
        if (pads[port] != NULL) return pads[port];
    return NULL;
}

static SDL_GamepadType pad_type(SDL_Gamepad *pad)
{
#ifdef RECOMP_INPUT_TEST_PAD_TYPE
    /* input_host_win32_test's virtual pads carry no PS3/PS4/PS5 identity. */
    const char *fake = getenv("RECOMP_TEST_PAD_TYPE");
    if (fake != NULL && pad != NULL) {
        if (strcmp(fake, "ps3") == 0) return SDL_GAMEPAD_TYPE_PS3;
        if (strcmp(fake, "ps4") == 0) return SDL_GAMEPAD_TYPE_PS4;
        if (strcmp(fake, "ps5") == 0) return SDL_GAMEPAD_TYPE_PS5;
        if (strcmp(fake, "xbox") == 0) return SDL_GAMEPAD_TYPE_XBOX360;
    }
#endif
    return pad != NULL ? SDL_GetGamepadType(pad) : SDL_GAMEPAD_TYPE_UNKNOWN;
}

static SDL_GamepadType active_pad_type(void)
{
    return pad_type(active_pad());
}

static bool playstation_type(SDL_GamepadType type)
{
    return type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
}

bool recomp_input_host_playstation_pad(void)
{
    return playstation_type(active_pad_type());
}

RecompInputPromptMode recomp_input_host_prompt_mode(void)
{
    const SDL_Gamepad *pad = active_pad();
    if (pad == NULL || last_input_keyboard) return RECOMP_INPUT_PROMPT_KEYBOARD;
    return playstation_type(active_pad_type()) ? RECOMP_INPUT_PROMPT_PLAYSTATION : RECOMP_INPUT_PROMPT_XBOX;
}

/* A PlayStation button's name on screen. The stick clicks are L3 and R3; the
   d-pad and the paddles keep the names private/controller.json uses. */
static const char *playstation_source_name(SDL_GamepadType type, int source)
{
    switch (source) {
    case PAD_A: return "Cross";
    case PAD_B: return "Circle";
    case PAD_X: return "Square";
    case PAD_Y: return "Triangle";
    case PAD_BACK:
        /* Each pad family prints its own Back button. */
        switch (type) {
        case SDL_GAMEPAD_TYPE_PS3: return "Select";
        case SDL_GAMEPAD_TYPE_PS4: return "Share";
        case SDL_GAMEPAD_TYPE_PS5: return "Create";
        default: return pad_sources[PAD_BACK].name;
        }
    case PAD_START:
        return type == SDL_GAMEPAD_TYPE_PS3 ? "Start" : "Options";
    case PAD_LB: return "L1";
    case PAD_RB: return "R1";
    case PAD_LT: return "L2";
    case PAD_RT: return "R2";
    case PAD_LS: return "L3";
    case PAD_RS: return "R3";
    default: return source >= 0 && source < PAD_SOURCES ? pad_sources[source].name : NULL;
    }
}

const char *recomp_input_host_source_label(bool pad, int source)
{
    const SDL_GamepadType type = active_pad_type();
    if (pad && playstation_type(type)) return playstation_source_name(type, source);
    return recomp_input_host_source_name(pad, source);
}

const char *recomp_input_host_port_source_label(uint32_t port, int source)
{
    const SDL_GamepadType type = port < RECOMP_INPUT_PORT_COUNT ? pad_type(pads[port]) : SDL_GAMEPAD_TYPE_UNKNOWN;
    if (playstation_type(type)) return playstation_source_name(type, source);
    return recomp_input_host_source_name(true, source);
}

const char *recomp_input_host_binding_label(unsigned binding)
{
    if (binding >= RECOMP_INPUT_BIND_COUNT) return NULL;
    return recomp_input_host_source_label(true, recomp_input_host_bound(binding, true));
}

int recomp_input_host_source(bool pad, const char *name)
{
    const int count = pad ? PAD_SOURCES : RECOMP_INPUT_KEY_COUNT;
    for (int source = 0; name != NULL && source < count; ++source) {
        const char *known = recomp_input_host_source_name(pad, source);
        size_t i = 0;
        while (known != NULL && known[i] != '\0' &&
               tolower((unsigned char)known[i]) == tolower((unsigned char)name[i])) ++i;
        if (known != NULL && known[i] == '\0' && name[i] == '\0') return source;
    }
    return -1;
}

static void load_bindings(void)
{
    lock_bindings();
    static bool loaded;
    if (loaded) {
        unlock_bindings();
        return;
    }
    loaded = true;
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) memcpy(bindings[i].source, bindings[i].defaults, sizeof bindings[i].source);
    unlock_bindings();
}

/* Each binding's key (pad false) or host pad button, read once per sample. */
static void snapshot_sources(bool pad, int sources[RECOMP_INPUT_BIND_COUNT])
{
    load_bindings();
    lock_bindings();
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) sources[i] = bindings[i].source[pad];
    unlock_bindings();
}

void recomp_input_host_load_bindings(bool pad, const int sources[RECOMP_INPUT_BIND_COUNT],
    const bool given[RECOMP_INPUT_BIND_COUNT])
{
    load_bindings();
    lock_bindings();
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (given[i]) bindings[i].source[pad] = sources[i];
    /* A source given to one button leaves the button that had it by default. */
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        for (size_t j = 0; j < RECOMP_INPUT_BIND_COUNT; ++j)
            if (!given[i] && given[j] && bindings[i].source[pad] == bindings[j].source[pad]) bindings[i].source[pad] = -1;
    unlock_bindings();
}

/* With the lock held. */
static int *find_pad_set(const char *id)
{
    for (unsigned i = 0u; i < pad_set_count; ++i)
        if (strcmp(pad_sets[i]->id, id) == 0) return pad_sets[i]->source;
    return NULL;
}

/* With the lock held: the model's set, copied from the shared one if it has none. */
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
    pad_sets[pad_set_count++] = added;
    set = added->source;
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) set[i] = bindings[i].source[1];
    return set;
}

/* Each binding's host pad button for the pad on a port, read once per sample. */
static void snapshot_pad_sources(uint32_t port, int sources[RECOMP_INPUT_BIND_COUNT])
{
    load_bindings();
    lock_bindings();
    const int *set = pad_ids[port][0] != '\0' ? find_pad_set(pad_ids[port]) : NULL;
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) sources[i] = set != NULL ? set[i] : bindings[i].source[1];
    unlock_bindings();
}

bool recomp_input_host_pad_id(uint32_t port, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    lock_bindings();
    const bool present = port < RECOMP_INPUT_PORT_COUNT && pad_ids[port][0] != '\0' &&
        !(port == 0u && test_unplugged());
    strcpy(id, present ? pad_ids[port] : "");
    unlock_bindings();
    return present;
}

int recomp_input_host_pad_bound(unsigned binding, const char *pad_id)
{
    load_bindings();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return -1;
    lock_bindings();
    const int *set = pad_id != NULL ? find_pad_set(pad_id) : NULL;
    const int source = set != NULL ? set[binding] : bindings[binding].source[1];
    unlock_bindings();
    return source;
}

bool recomp_input_host_pad_bind(unsigned binding, const char *pad_id, int source)
{
    load_bindings();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return false;
    if (source < 0) source = bindings[binding].defaults[1];
    bool bound = false;
    lock_bindings();
    int *set = recomp_input_host_source_name(true, source) != NULL ? own_pad_set(pad_id) : NULL;
    if (set != NULL) {
        for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
            if (set[i] == source) set[i] = set[binding];
        set[binding] = source;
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
    load_bindings();
    lock_bindings();
    int *set = own_pad_set(pad_id);
    for (size_t i = 0; set != NULL && i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (given[i]) set[i] = sources[i];
    /* A source given to one button leaves the button that had it by default. */
    for (size_t i = 0; set != NULL && i < RECOMP_INPUT_BIND_COUNT; ++i)
        for (size_t j = 0; j < RECOMP_INPUT_BIND_COUNT; ++j)
            if (!given[i] && given[j] && set[i] == set[j]) set[i] = -1;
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
    return binding < RECOMP_INPUT_BIND_COUNT ? bindings[binding].name : NULL;
}

int recomp_input_host_bound(unsigned binding, bool pad)
{
    load_bindings();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return -1;
    lock_bindings();
    const int source = bindings[binding].source[pad];
    unlock_bindings();
    return source;
}

void recomp_input_host_bind(unsigned binding, bool pad, int source)
{
    load_bindings();
    if (binding >= RECOMP_INPUT_BIND_COUNT) return;
    lock_bindings();
    if (source < 0) source = bindings[binding].defaults[pad];
    if (recomp_input_host_source_name(pad, source) == NULL) {
        unlock_bindings();
        return;
    }
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i)
        if (bindings[i].source[pad] == source) bindings[i].source[pad] = bindings[binding].source[pad];
    bindings[binding].source[pad] = source;
    unlock_bindings();
}

/* recomp_input_host_test has no window; only its target defines RECOMP_INPUT_TEST_FOCUSED,
   so RECOMP_TEST_FOCUSED never takes the focus check away in the game. */
static bool test_focused(void)
{
#ifdef RECOMP_INPUT_TEST_FOCUSED
    static int set = -1;
    if (set < 0) set = getenv("RECOMP_TEST_FOCUSED") != NULL;
    return set != 0;
#else
    return false;
#endif
}

static RecompInputGamepad keyboard_buttons; /* what the keymap pressed in the last sample */

void recomp_input_host_keyboard_buttons(RecompInputGamepad *pressed_buttons)
{
    *pressed_buttons = keyboard_buttons;
}

void recomp_input_host_set_keyboard_port(uint32_t port)
{
    if (port >= RECOMP_INPUT_PORT_COUNT) return;
    lock_bindings();
    keyboard_port = port;
    unlock_bindings();
}

uint32_t recomp_input_host_keyboard_port(void)
{
    lock_bindings();
    const uint32_t port = keyboard_port;
    unlock_bindings();
    return port;
}

static const char *test_unplug_file(void)
{
    static const char *path;
    static bool read;
    if (!read) {
        read = true;
        path = getenv("RECOMP_TEST_UNPLUG");
        if (path != NULL && *path == '\0') path = NULL;
    }
    return path;
}

static bool test_unplugged(void)
{
    const char *path = test_unplug_file();
    FILE *file = path != NULL ? fopen(path, "rb") : NULL;
    if (file == NULL) return false;
    fclose(file);
    return true;
}

/* SDL starts lazily on the guest thread that polls it. There is no SDL event
   loop; SDL_UpdateGamepads pumps it. A new gamepad takes the lowest free port
   and keeps it until it disconnects. */
/* The identity of an open pad, for recomp_input_host_pad_id. */
static void pad_identity(SDL_Gamepad *pad, SDL_JoystickID joystick, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    const unsigned vendor = SDL_GetGamepadVendor(pad), product = SDL_GetGamepadProduct(pad);
    if (vendor != 0u || product != 0u) {
        snprintf(id, RECOMP_INPUT_PAD_ID_MAX, "%04x:%04x", vendor, product);
        return;
    }
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(joystick), guid, sizeof guid);
    snprintf(id, RECOMP_INPUT_PAD_ID_MAX, "guid:%s", guid);
}

static void set_pad_id(uint32_t port, const char *id, const char *name)
{
    lock_bindings();
    strcpy(pad_ids[port], id);
    snprintf(pad_names[port], RECOMP_INPUT_PAD_NAME_MAX, "%s", name);
    unlock_bindings();
}

static void update_pads(void)
{
    static bool initialized;

    if (!initialized) {
        initialized = true;
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_GAMEPAD)) {
            fprintf(stderr, "recomp input: SDL gamepad init failed: %s\n", SDL_GetError());
        }
        SDL_SetJoystickEventsEnabled(false);
        SDL_SetGamepadEventsEnabled(false);
    }
    SDL_UpdateGamepads();
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
        if (pads[port] != NULL && !SDL_GamepadConnected(pads[port])) {
            SDL_CloseGamepad(pads[port]);
            pads[port] = NULL;
            set_pad_id(port, "", "");
        }
    }
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids != NULL && i < count; ++i) {
        uint32_t free_port = RECOMP_INPUT_PORT_COUNT;
        bool open = false;
        for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
            if (pads[port] == NULL) {
                if (free_port == RECOMP_INPUT_PORT_COUNT) free_port = port;
            } else if (SDL_GetGamepadID(pads[port]) == ids[i]) {
                open = true;
            }
        }
        if (!open && free_port < RECOMP_INPUT_PORT_COUNT) {
            pads[free_port] = SDL_OpenGamepad(ids[i]);
            if (pads[free_port] != NULL) {
                char pad_id[RECOMP_INPUT_PAD_ID_MAX];
                pad_identity(pads[free_port], ids[i], pad_id);
                const char *name = SDL_GetGamepadName(pads[free_port]);
                set_pad_id(free_port, pad_id, name != NULL ? name : "");
                fprintf(stderr, "recomp input: gamepad '%s' (%s) on port=%u\n",
                    name != NULL ? name : "", pad_id, (unsigned)free_port);
            }
        }
    }
    SDL_free(ids);
}

void recomp_input_host_set_vibration(
    uint32_t port,
    uint16_t left_motor,
    uint16_t right_motor)
{
    static uint32_t traced[RECOMP_INPUT_PORT_COUNT];
    uint32_t motors = (uint32_t)left_motor << 16 | right_motor;

    if (port >= RECOMP_INPUT_PORT_COUNT || !pad_owner(false) || pads[port] == NULL) {
        return;
    }
    /* SDL sends only changed values and keeps a held value alive. */
    bool sent = SDL_RumbleGamepad(pads[port], left_motor, right_motor, RUMBLE_DURATION_MS);
    if (trace_enabled() && traced[port] != motors) {
        traced[port] = motors;
        fprintf(stderr, "recomp input: vibration port=%u left=%u right=%u sent=%u\n",
            (unsigned)port, (unsigned)left_motor, (unsigned)right_motor, (unsigned)sent);
    }
}

void recomp_input_host_stop_vibration(void)
{
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port) {
        recomp_input_host_set_vibration(port, 0u, 0u);
    }
}

static void trace_sample(
    const RecompInputGamepad *pad, SDL_Gamepad *host, bool is_focused)
{
    static bool seen;
    static unsigned lines;
    static RecompInputGamepad previous;
    static SDL_JoystickID previous_id;
    static bool previous_focused;
    if (!trace_enabled() || lines >= 4096u) return;
    SDL_JoystickID id = host != NULL ? SDL_GetGamepadID(host) : 0;
    if (seen && memcmp(&previous, pad, sizeof previous) == 0 &&
        previous_id == id && previous_focused == is_focused) return;
    const char *host_name = host != NULL ? SDL_GetGamepadName(host) : NULL;
    fprintf(stderr,
        "[DEBUG-r501-input] tick_ms=%llu pad='%s' focused=%u"
        " digital=%04x analog=%02x,%02x,%02x,%02x,%02x,%02x,%02x,%02x"
        " axes=%d,%d,%d,%d\n",
        tick_ms(), host_name != NULL ? host_name : "none",
        is_focused ? 1u : 0u,
        (unsigned)pad->buttons, pad->analog_buttons[0], pad->analog_buttons[1],
        pad->analog_buttons[2], pad->analog_buttons[3], pad->analog_buttons[4],
        pad->analog_buttons[5], pad->analog_buttons[6], pad->analog_buttons[7],
        pad->thumb_lx, pad->thumb_ly, pad->thumb_rx, pad->thumb_ry);
    previous = *pad;
    previous_id = id;
    previous_focused = is_focused;
    seen = true;
    ++lines;
}

/* How far a host pad button is pressed: 0 or 0xff, or 0..0xff for a trigger. */
static uint8_t source_value(SDL_Gamepad *gamepad, int source)
{
    if (source < 0 || source >= PAD_SOURCES) return 0u;
    /* SDL triggers are 0..32767; the guest expects 0..255. */
    if (pad_sources[source].axis >= 0)
        return (uint8_t)(SDL_GetGamepadAxis(gamepad, (SDL_GamepadAxis)pad_sources[source].axis) >> 7);
    return SDL_GetGamepadButton(gamepad, (SDL_GamepadButton)pad_sources[source].button) ? 0xffu : 0u;
}

/* SDL Y axes point down; XInput Y axes point up. */
static int16_t up_axis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    int16_t down = SDL_GetGamepadAxis(gamepad, axis);
    return down == INT16_MIN ? INT16_MAX : (int16_t)-down;
}

static void read_pad(uint32_t port, SDL_Gamepad *host, RecompInputGamepad *gamepad)
{
    int sources[RECOMP_INPUT_BIND_COUNT];
    snapshot_pad_sources(port, sources);
    if (SDL_GetGamepadButton(host, SDL_GAMEPAD_BUTTON_LEFT_STICK)) gamepad->buttons |= XBOX_LEFT_THUMB;
    if (SDL_GetGamepadButton(host, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) gamepad->buttons |= XBOX_RIGHT_THUMB;
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
        const uint8_t value = source_value(host, sources[i]);
        if (bindings[i].button != 0u) {
            if (value > RECOMP_INPUT_ANALOG_DOWN) gamepad->buttons |= bindings[i].button;
        } else if (value > gamepad->analog_buttons[bindings[i].analog]) {
            gamepad->analog_buttons[bindings[i].analog] = value;
        }
    }
    gamepad->thumb_lx = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_LEFTX);
    gamepad->thumb_ly = up_axis(host, SDL_GAMEPAD_AXIS_LEFTY);
    gamepad->thumb_rx = SDL_GetGamepadAxis(host, SDL_GAMEPAD_AXIS_RIGHTX);
    gamepad->thumb_ry = up_axis(host, SDL_GAMEPAD_AXIS_RIGHTY);
}

static RecompInputCaptureHook capture_hook;

void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook)
{
    capture_hook = hook;
}

static bool sample(uint32_t port, RecompInputGamepad *gamepad);

bool recomp_input_host_sample(uint32_t port, RecompInputGamepad *gamepad)
{
    const bool present = sample(port, gamepad);
    if (present && capture_hook != NULL) {
        const uint16_t stick_clicks = gamepad->buttons & (XBOX_LEFT_THUMB | XBOX_RIGHT_THUMB);
        /* Port 0's right stick click is the free camera's own. */
        if (port == 0u) gamepad->buttons &= (uint16_t)~XBOX_RIGHT_THUMB;
        capture_hook(port, gamepad, stick_clicks);
    }
    return present;
}

static bool pad_has_input(const RecompInputGamepad *gamepad)
{
    if (gamepad->buttons != 0u) return true;
    for (unsigned i = 0u; i < RECOMP_INPUT_ANALOG_BUTTON_COUNT; ++i)
        if (gamepad->analog_buttons[i] > RECOMP_INPUT_ANALOG_DOWN) return true;
    return gamepad->thumb_lx > 16000 || gamepad->thumb_lx < -16000 ||
        gamepad->thumb_ly > 16000 || gamepad->thumb_ly < -16000 ||
        gamepad->thumb_rx > 16000 || gamepad->thumb_rx < -16000 ||
        gamepad->thumb_ry > 16000 || gamepad->thumb_ry < -16000;
}

static bool sample_keyboard(void)
{
    memset(&keyboard_buttons, 0, sizeof keyboard_buttons);
    if (!focused() && !test_focused()) {
        recomp_input_keyboard_reset();
        keyboard_last_focused = false;
        keyboard_snapshot_generation = recomp_input_keyboard_generation();
        return false;
    }
    keyboard_last_focused = true;
    keyboard_snapshot_generation = recomp_input_keyboard_generation();
    recomp_input_keyboard_sample(keyboard);
    int sources[RECOMP_INPUT_BIND_COUNT];
    snapshot_sources(false, sources);
    for (size_t i = 0; i < RECOMP_INPUT_BIND_COUNT; ++i) {
        if (sources[i] < 0 || !pressed(sources[i])) continue;
        if (bindings[i].button != 0u) keyboard_buttons.buttons |= bindings[i].button;
        else keyboard_buttons.analog_buttons[bindings[i].analog] = 0xffu;
    }
    if (pad_has_input(&keyboard_buttons)) last_input_keyboard = true;
    return true;
}

static bool sample(uint32_t port, RecompInputGamepad *gamepad)
{
    if (gamepad == NULL || port >= RECOMP_INPUT_PORT_COUNT) {
        return false;
    }
    memset(gamepad, 0, sizeof *gamepad);
    if (!pad_owner(true)) return false;
    update_pads();
    SDL_Gamepad *host = port == 0u && test_unplugged() ? NULL : pads[port];
    if (host != NULL) {
        read_pad(port, host, gamepad);
        if (pad_has_input(gamepad)) last_input_keyboard = false;
    }
    const uint32_t kb_port = recomp_input_host_keyboard_port();
    if (port == 0u || port == kb_port) {
        /* Share one keyboard snapshot between port 0 (for host hotkeys) and a
           nonzero kb_port within a polling pass, regardless of which port is
           sampled first. Any repeated port, port change, focus change or new
           key event starts a fresh snapshot. */
        const uint8_t bit = (uint8_t)(1u << port);
        const uint32_t gen = recomp_input_keyboard_generation();
        const bool now_focused = focused() || test_focused();
        if (kb_port == 0u || keyboard_snapshot_port != kb_port ||
            keyboard_snapshot_seen == 0u || (keyboard_snapshot_seen & bit) != 0u ||
            keyboard_snapshot_generation != gen || keyboard_last_focused != now_focused) {
            sample_keyboard();
            keyboard_snapshot_port = kb_port;
            keyboard_snapshot_seen = kb_port == 0u ? 0u : bit;
        } else {
            keyboard_snapshot_seen |= bit;
        }
    }
    if (port != kb_port) {
        if (port == 0u) trace_sample(gamepad, host, keyboard_last_focused);
        /* Port 0 stays connected in input_adapter.c; return a zeroed sample
           when no host pad is present so stale buttons do not linger. */
        return port == 0u || host != NULL;
    }
    if (keyboard_last_focused) {
        gamepad->buttons |= keyboard_buttons.buttons;
        for (unsigned i = 0; i < RECOMP_INPUT_ANALOG_BUTTON_COUNT; ++i)
            gamepad->analog_buttons[i] |= keyboard_buttons.analog_buttons[i];
    }
    if (port == 0u) trace_sample(gamepad, host, keyboard_last_focused);
    return true;
}

bool recomp_input_host_pad_connected(uint32_t port)
{
    if (port >= RECOMP_INPUT_PORT_COUNT) return false;
    if (port == 0u && test_unplug_file() != NULL) return !test_unplugged();
    lock_bindings();
    const bool present = pad_ids[port][0] != '\0';
    unlock_bindings();
    return present;
}

bool recomp_input_host_pad_name(uint32_t port, char name[RECOMP_INPUT_PAD_NAME_MAX])
{
    name[0] = '\0';
    if (port >= RECOMP_INPUT_PORT_COUNT || (port == 0u && test_unplugged())) return false;
    lock_bindings();
    const bool present = pad_ids[port][0] != '\0';
    strcpy(name, present ? pad_names[port] : "");
    unlock_bindings();
    return present;
}

int recomp_input_host_take_press(bool pad)
{
    static bool was[2][RECOMP_INPUT_KEY_COUNT];
    int found = -1;
    if (!pad_owner(false)) return -1; /* the edge state below is the owner's */
    const int count = pad ? PAD_SOURCES : RECOMP_INPUT_KEY_COUNT;
    const bool keys = focused() || test_focused();
    for (int source = 0; source < count; ++source) {
        bool down = false;
        if (!pad) down = keys && recomp_input_host_source_name(false, source) != NULL && pressed(source);
        for (uint32_t port = 0u; pad && port < RECOMP_INPUT_PORT_COUNT; ++port)
            down = down || (pads[port] != NULL && source_value(pads[port], source) > RECOMP_INPUT_ANALOG_DOWN);
        if (down && !was[pad][source] && found < 0) found = source;
        was[pad][source] = down;
    }
    return found;
}

int recomp_input_host_take_press_on(uint32_t port)
{
    static bool was[RECOMP_INPUT_PORT_COUNT][PAD_SOURCES];
    int found = -1;
    if (port >= RECOMP_INPUT_PORT_COUNT || !pad_owner(false)) return -1;
    for (int source = 0; source < PAD_SOURCES; ++source) {
        const bool down = pads[port] != NULL && source_value(pads[port], source) > RECOMP_INPUT_ANALOG_DOWN;
        if (down && !was[port][source] && found < 0) found = source;
        was[port][source] = down;
    }
    return found;
}

static int host_key_vk(RecompInputHostKey key)
{
    switch (key) {
    case RECOMP_INPUT_HOST_KEY_F1: return VK_F1;
    case RECOMP_INPUT_HOST_KEY_GRAVE: return VK_OEM_3;
    case RECOMP_INPUT_HOST_KEY_F12: return VK_F12;
    case RECOMP_INPUT_HOST_KEY_W: return 'W';
    case RECOMP_INPUT_HOST_KEY_A: return 'A';
    case RECOMP_INPUT_HOST_KEY_S: return 'S';
    case RECOMP_INPUT_HOST_KEY_D: return 'D';
    case RECOMP_INPUT_HOST_KEY_Q: return 'Q';
    case RECOMP_INPUT_HOST_KEY_E: return 'E';
    case RECOMP_INPUT_HOST_KEY_R: return 'R';
    case RECOMP_INPUT_HOST_KEY_Z: return 'Z';
    case RECOMP_INPUT_HOST_KEY_X: return 'X';
    case RECOMP_INPUT_HOST_KEY_C: return 'C';
    case RECOMP_INPUT_HOST_KEY_P: return 'P';
    case RECOMP_INPUT_HOST_KEY_H: return 'H';
    case RECOMP_INPUT_HOST_KEY_PERIOD: return VK_OEM_PERIOD;
    case RECOMP_INPUT_HOST_KEY_BACKSLASH: return VK_OEM_5;
    case RECOMP_INPUT_HOST_KEY_UP: return VK_UP;
    case RECOMP_INPUT_HOST_KEY_DOWN: return VK_DOWN;
    case RECOMP_INPUT_HOST_KEY_LEFT: return VK_LEFT;
    case RECOMP_INPUT_HOST_KEY_RIGHT: return VK_RIGHT;
    case RECOMP_INPUT_HOST_KEY_RETURN: return VK_RETURN;
    case RECOMP_INPUT_HOST_KEY_BACKSPACE: return VK_BACK;
    case RECOMP_INPUT_HOST_KEY_SHIFT: return VK_SHIFT;
    case RECOMP_INPUT_HOST_KEY_CONTROL: return VK_CONTROL;
    case RECOMP_INPUT_HOST_KEY_ALT: return VK_MENU;
    case RECOMP_INPUT_HOST_KEY_ESCAPE: return VK_ESCAPE;
    case RECOMP_INPUT_HOST_KEY_F3: return VK_F3;
    case RECOMP_INPUT_HOST_KEY_F4: return VK_F4;
    case RECOMP_INPUT_HOST_KEY_F5: return VK_F5;
    case RECOMP_INPUT_HOST_KEY_LEFT_BRACKET: return VK_OEM_4;
    case RECOMP_INPUT_HOST_KEY_RIGHT_BRACKET: return VK_OEM_6;
    case RECOMP_INPUT_HOST_KEY_COUNT: break;
    }
    return -1;
}

bool recomp_input_host_key(RecompInputHostKey key)
{
    if (!focused()) return false;
    const int vk = host_key_vk(key);
    return vk >= 0 ? pressed(vk) : false;
}

bool recomp_input_host_key_bound(RecompInputHostKey key)
{
    const int vk = host_key_vk(key);
    if (vk < 0) return false;
    load_bindings();
    bool bound = false;
    lock_bindings();
    for (unsigned b = 0u; b < RECOMP_INPUT_BIND_COUNT; ++b) {
        if (bindings[b].source[0] == vk) {
            bound = true;
            break;
        }
    }
    unlock_bindings();
    return bound;
}

bool recomp_input_host_mouse_drag(float *dx, float *dy)
{
    static bool dragging;
    static float last_x, last_y;
    float x = 0.0f, y = 0.0f;
    bool held = false;

    *dx = *dy = 0.0f;
    if (focused()) {
#ifdef _WIN32
        /* GetAsyncKeyState reads physical buttons; swapped buttons put the
           logical right one on the left. */
        const int right = GetSystemMetrics(SM_SWAPBUTTON) ? VK_LBUTTON : VK_RBUTTON;
        POINT point = {0, 0};
        held = (GetAsyncKeyState(right) & 0x8000) != 0 && GetCursorPos(&point);
        if (held && !dragging) {
            /* A drag starts only over the game's client area. */
            HWND window = GetForegroundWindow();
            POINT client = point;
            RECT area;
            held = ScreenToClient(window, &client) && GetClientRect(window, &area) &&
                PtInRect(&area, client);
        }
        x = (float)point.x;
        y = (float)point.y;
#else
        held = (SDL_GetMouseState(&x, &y) & SDL_BUTTON_RMASK) != 0u;
#endif
    }
    if (held && dragging) {
        *dx = x - last_x;
        *dy = y - last_y;
    }
    dragging = held;
    last_x = x;
    last_y = y;
    return held;
}
