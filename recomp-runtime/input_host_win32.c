#include "input_host_win32.h"
#include "input_bindings.h"
#include "input_pulse_source.h"
#include "input_keyboard_win32.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <SDL3/SDL.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Protects cross-thread host pad metadata, owner thread id and keyboard port. */
#ifdef _WIN32
static SRWLOCK host_lock = SRWLOCK_INIT;
#define lock_host() AcquireSRWLockExclusive(&host_lock)
#define unlock_host() ReleaseSRWLockExclusive(&host_lock)
#else
#include <pthread.h>
static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock_host() pthread_mutex_lock(&host_lock)
#define unlock_host() pthread_mutex_unlock(&host_lock)
#endif

enum {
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
static uint32_t keyboard_text_exit_generation;

#ifdef _WIN32
static uint8_t async_swallowed[RECOMP_INPUT_KEY_COUNT];

static void sync_text_swallow(bool text_wanted, bool clear_cached_keyboard)
{
    const uint32_t exit_gen = recomp_input_keyboard_text_exit_generation();
    const bool exited = keyboard_text_exit_generation != exit_gen;
    if (exited) {
        keyboard_text_exit_generation = exit_gen;
        if (clear_cached_keyboard) memset(keyboard, 0, sizeof keyboard);
    }
    if (text_wanted || exited) {
        for (int k = 0; k < (int)RECOMP_INPUT_KEY_COUNT; ++k) {
            if ((GetAsyncKeyState(k) & 0x8000) != 0) async_swallowed[k] = 1u;
        }
    }
    if (!text_wanted) {
        for (int k = 0; k < (int)RECOMP_INPUT_KEY_COUNT; ++k) {
            if (async_swallowed[k] && (GetAsyncKeyState(k) & 0x8000) == 0) async_swallowed[k] = 0u;
        }
    }
}

static bool pressed(int key)
{
    if (key < 0 || key >= (int)RECOMP_INPUT_KEY_COUNT) return false;
    if (recomp_input_keyboard_text_wanted()) return false;
    return keyboard[key] != 0u || (!async_swallowed[key] && (GetAsyncKeyState(key) & 0x8000) != 0);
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
    VK_OEM_PLUS = 0xbb, VK_OEM_MINUS = 0xbd, VK_OEM_PERIOD = 0xbe, VK_OEM_3 = 0xc0, VK_OEM_4 = 0xdb, VK_OEM_5 = 0xdc, VK_OEM_6 = 0xdd, VK_ESCAPE = 0x1b,
};

static void sync_text_swallow(bool text_wanted, bool clear_cached_keyboard)
{
    (void)text_wanted;
    const uint32_t exit_gen = recomp_input_keyboard_text_exit_generation();
    if (keyboard_text_exit_generation != exit_gen) {
        keyboard_text_exit_generation = exit_gen;
        if (clear_cached_keyboard) memset(keyboard, 0, sizeof keyboard);
    }
}

static bool pressed(int key)
{
    if (key < 0 || key >= (int)RECOMP_INPUT_KEY_COUNT) return false;
    if (recomp_input_keyboard_text_wanted()) return false;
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

/* Maps each host pad source index (input_bindings.h) to its SDL button or axis. */
static const struct { int button, axis; } sdl_pad_sources[RECOMP_INPUT_PAD_SOURCE_COUNT] = {
    [RECOMP_INPUT_PAD_SOURCE_A] = {SDL_GAMEPAD_BUTTON_SOUTH, -1},
    [RECOMP_INPUT_PAD_SOURCE_B] = {SDL_GAMEPAD_BUTTON_EAST, -1},
    [RECOMP_INPUT_PAD_SOURCE_X] = {SDL_GAMEPAD_BUTTON_WEST, -1},
    [RECOMP_INPUT_PAD_SOURCE_Y] = {SDL_GAMEPAD_BUTTON_NORTH, -1},
    [RECOMP_INPUT_PAD_SOURCE_BACK] = {SDL_GAMEPAD_BUTTON_BACK, -1},
    [RECOMP_INPUT_PAD_SOURCE_START] = {SDL_GAMEPAD_BUTTON_START, -1},
    [RECOMP_INPUT_PAD_SOURCE_LB] = {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1},
    [RECOMP_INPUT_PAD_SOURCE_RB] = {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1},
    [RECOMP_INPUT_PAD_SOURCE_LT] = {-1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
    [RECOMP_INPUT_PAD_SOURCE_RT] = {-1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    [RECOMP_INPUT_PAD_SOURCE_LS] = {SDL_GAMEPAD_BUTTON_LEFT_STICK, -1},
    [RECOMP_INPUT_PAD_SOURCE_RS] = {SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1},
    [RECOMP_INPUT_PAD_SOURCE_UP] = {SDL_GAMEPAD_BUTTON_DPAD_UP, -1},
    [RECOMP_INPUT_PAD_SOURCE_DOWN] = {SDL_GAMEPAD_BUTTON_DPAD_DOWN, -1},
    [RECOMP_INPUT_PAD_SOURCE_LEFT] = {SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1},
    [RECOMP_INPUT_PAD_SOURCE_RIGHT] = {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, -1},
    [RECOMP_INPUT_PAD_SOURCE_MISC] = {SDL_GAMEPAD_BUTTON_MISC1, -1},
    [RECOMP_INPUT_PAD_SOURCE_P1] = {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, -1},
    [RECOMP_INPUT_PAD_SOURCE_P2] = {SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, -1},
    [RECOMP_INPUT_PAD_SOURCE_P3] = {SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, -1},
    [RECOMP_INPUT_PAD_SOURCE_P4] = {SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, -1},
    [RECOMP_INPUT_PAD_SOURCE_TOUCHPAD] = {SDL_GAMEPAD_BUTTON_TOUCHPAD, -1},
};

static char pad_ids[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_ID_MAX];
/* SDL frees its name string with the pad, so the menus get this copy. */
static char pad_names[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_NAME_MAX];
static RecompInputPadRebindPredicate pad_rebind_predicate;
static RecompInputPadTransition pad_transitions[RECOMP_INPUT_PORT_COUNT];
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
    lock_host();
    if (pad_thread == 0) {
        if (!claim) {
            unlock_host();
            return false;
        }
        pad_thread = self;
    }
    const bool owner = pad_thread == self;
    const bool warn = !owner && !warned;
    if (warn) warned = true;
    unlock_host();
    if (warn) fprintf(stderr, "recomp input: pads belong to thread %llu; thread %llu gets no input\n",
        (unsigned long long)pad_thread, (unsigned long long)self);
    return owner;
}

/* The pad the menus speak for: port 0's, else the first connected. */
static SDL_Gamepad *active_pad(void)
{
    for (uint32_t port = 0u; port < RECOMP_INPUT_PORT_COUNT; ++port)
        if (pads[port] != NULL) return pads[port];
    return NULL;
}

static RecompInputPadFamily pad_family(SDL_Gamepad *pad)
{
#ifdef RECOMP_INPUT_TEST_PAD_TYPE
    /* input_host_win32_test's virtual pads carry no PS3/PS4/PS5 identity. */
    const char *fake = getenv("RECOMP_TEST_PAD_TYPE");
    if (fake != NULL && pad != NULL) {
        if (strcmp(fake, "ps3") == 0) return RECOMP_INPUT_PAD_FAMILY_PS3;
        if (strcmp(fake, "ps4") == 0) return RECOMP_INPUT_PAD_FAMILY_PS4;
        if (strcmp(fake, "ps5") == 0) return RECOMP_INPUT_PAD_FAMILY_PS5;
        if (strcmp(fake, "xbox") == 0) return RECOMP_INPUT_PAD_FAMILY_XBOX;
    }
#endif
    if (pad == NULL) return RECOMP_INPUT_PAD_FAMILY_XBOX;
    switch (SDL_GetGamepadType(pad)) {
    case SDL_GAMEPAD_TYPE_PS3: return RECOMP_INPUT_PAD_FAMILY_PS3;
    case SDL_GAMEPAD_TYPE_PS4: return RECOMP_INPUT_PAD_FAMILY_PS4;
    case SDL_GAMEPAD_TYPE_PS5: return RECOMP_INPUT_PAD_FAMILY_PS5;
    default: return RECOMP_INPUT_PAD_FAMILY_XBOX;
    }
}

bool recomp_input_host_playstation_pad(void)
{
    return pad_family(active_pad()) != RECOMP_INPUT_PAD_FAMILY_XBOX;
}

bool recomp_input_host_port_playstation_pad(uint32_t port)
{
    return port < RECOMP_INPUT_PORT_COUNT && pad_family(pads[port]) != RECOMP_INPUT_PAD_FAMILY_XBOX;
}

RecompInputPromptMode recomp_input_host_prompt_mode(void)
{
    SDL_Gamepad *pad = active_pad();
    if (pad == NULL || last_input_keyboard) return RECOMP_INPUT_PROMPT_KEYBOARD;
    return pad_family(pad) != RECOMP_INPUT_PAD_FAMILY_XBOX
        ? RECOMP_INPUT_PROMPT_PLAYSTATION : RECOMP_INPUT_PROMPT_XBOX;
}

const char *recomp_input_host_source_label(bool pad, int source)
{
    return recomp_input_bindings_source_label(pad_family(active_pad()), pad, source);
}

const char *recomp_input_host_port_source_label(uint32_t port, int source)
{
    SDL_Gamepad *pad = port < RECOMP_INPUT_PORT_COUNT ? pads[port] : NULL;
    return recomp_input_bindings_source_label(pad_family(pad), true, source);
}

const char *recomp_input_host_binding_label(unsigned binding)
{
    const int source = recomp_input_bindings_default_pad_source(binding);
    return source >= 0 ? recomp_input_host_source_label(true, source) : NULL;
}

bool recomp_input_host_pad_id(uint32_t port, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    lock_host();
    const bool present = port < RECOMP_INPUT_PORT_COUNT && pad_ids[port][0] != '\0' &&
        !(port == 0u && test_unplugged());
    strcpy(id, present ? pad_ids[port] : "");
    unlock_host();
    return present;
}

void recomp_input_host_set_pad_rebind_predicate(RecompInputPadRebindPredicate predicate)
{
    lock_host();
    pad_rebind_predicate = predicate;
    unlock_host();
}

static bool pad_rebind_active(void)
{
    lock_host();
    const RecompInputPadRebindPredicate predicate = pad_rebind_predicate;
    unlock_host();
    return predicate == NULL || predicate();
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
    if (recomp_input_keyboard_text_wanted()) {
        memset(pressed_buttons, 0, sizeof *pressed_buttons);
        return;
    }
    *pressed_buttons = keyboard_buttons;
}

void recomp_input_host_set_keyboard_port(uint32_t port)
{
    if (port >= RECOMP_INPUT_PORT_COUNT) return;
    lock_host();
    keyboard_port = port;
    unlock_host();
}

uint32_t recomp_input_host_keyboard_port(void)
{
    lock_host();
    const uint32_t port = keyboard_port;
    unlock_host();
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
    lock_host();
    strcpy(pad_ids[port], id);
    snprintf(pad_names[port], RECOMP_INPUT_PAD_NAME_MAX, "%s", name);
    unlock_host();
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
            memset(&pad_transitions[port], 0, sizeof pad_transitions[port]);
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
    if (source < 0 || source >= RECOMP_INPUT_PAD_SOURCE_COUNT) return 0u;
    /* SDL triggers are 0..32767; the guest expects 0..255. */
    if (sdl_pad_sources[source].axis >= 0)
        return (uint8_t)(SDL_GetGamepadAxis(gamepad, (SDL_GamepadAxis)sdl_pad_sources[source].axis) >> 7);
    return SDL_GetGamepadButton(gamepad, (SDL_GamepadButton)sdl_pad_sources[source].button) ? 0xffu : 0u;
}

/* SDL Y axes point down; XInput Y axes point up. */
static int16_t up_axis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis)
{
    int16_t down = SDL_GetGamepadAxis(gamepad, axis);
    return down == INT16_MIN ? INT16_MAX : (int16_t)-down;
}

static void read_pad(uint32_t port, SDL_Gamepad *host, RecompInputGamepad *gamepad)
{
    uint8_t values[RECOMP_INPUT_PAD_SOURCE_COUNT];
    for (int s = 0; s < RECOMP_INPUT_PAD_SOURCE_COUNT; ++s) values[s] = source_value(host, s);
    if (SDL_GetGamepadButton(host, SDL_GAMEPAD_BUTTON_LEFT_STICK)) gamepad->buttons |= XBOX_LEFT_THUMB;
    if (SDL_GetGamepadButton(host, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) gamepad->buttons |= XBOX_RIGHT_THUMB;
    recomp_input_bindings_apply_pad(&pad_transitions[port], pad_ids[port], pad_rebind_active(), values, gamepad);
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
        memset(keyboard, 0, sizeof keyboard);
#ifdef _WIN32
        memset(async_swallowed, 0, sizeof async_swallowed);
#endif
        keyboard_last_focused = false;
        keyboard_snapshot_generation = recomp_input_keyboard_generation();
        return false;
    }
    keyboard_last_focused = true;
    keyboard_snapshot_generation = recomp_input_keyboard_generation();
    recomp_input_keyboard_sample(keyboard);
    const bool text_wanted = recomp_input_keyboard_text_wanted();
    sync_text_swallow(text_wanted, false);
    if (text_wanted) return true;
    recomp_input_bindings_apply_keyboard(pressed, &keyboard_buttons);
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
    lock_host();
    const bool present = pad_ids[port][0] != '\0';
    unlock_host();
    return present;
}

bool recomp_input_host_pad_name(uint32_t port, char name[RECOMP_INPUT_PAD_NAME_MAX])
{
    name[0] = '\0';
    if (port >= RECOMP_INPUT_PORT_COUNT || (port == 0u && test_unplugged())) return false;
    lock_host();
    const bool present = pad_ids[port][0] != '\0';
    strcpy(name, present ? pad_names[port] : "");
    unlock_host();
    return present;
}

int recomp_input_host_take_press(bool pad)
{
    static bool was[2][RECOMP_INPUT_KEY_COUNT];
    int found = -1;
    if (!pad_owner(false)) return -1; /* the edge state below is the owner's */
    const int count = pad ? RECOMP_INPUT_PAD_SOURCE_COUNT : RECOMP_INPUT_KEY_COUNT;
    const bool text_wanted = !pad && recomp_input_keyboard_text_wanted();
    if (!pad) sync_text_swallow(text_wanted, true);
    const bool keys = !text_wanted && (focused() || test_focused());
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
    static bool was[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_SOURCE_COUNT];
    int found = -1;
    if (port >= RECOMP_INPUT_PORT_COUNT || !pad_owner(false)) return -1;
    for (int source = 0; source < RECOMP_INPUT_PAD_SOURCE_COUNT; ++source) {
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
    case RECOMP_INPUT_HOST_KEY_MINUS: return VK_OEM_MINUS;
    case RECOMP_INPUT_HOST_KEY_EQUALS: return VK_OEM_PLUS;
    case RECOMP_INPUT_HOST_KEY_COUNT: break;
    }
    return -1;
}

bool recomp_input_host_key(RecompInputHostKey key)
{
    if (!focused() && !test_focused()) return false;
    const bool text_wanted = recomp_input_keyboard_text_wanted();
    sync_text_swallow(text_wanted, true);
    if (text_wanted) return false;
    const int vk = host_key_vk(key);
    return vk >= 0 ? pressed(vk) : false;
}

bool recomp_input_host_key_bound(RecompInputHostKey key)
{
    return recomp_input_bindings_key_bound(host_key_vk(key));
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
