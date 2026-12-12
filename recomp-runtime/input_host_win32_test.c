#include "input_host_win32.h"
#include "input_bindings.h"
#include "input_pulse_source.h"
#include "input_keyboard_win32.h"
#include "rebind.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #condition); return 1; } } while (0)

static int pad_source(const char *name)
{
    for (int i = 0; recomp_input_host_source_name(true, i) != NULL; ++i)
        if (strcmp(recomp_input_host_source_name(true, i), name) == 0) return i;
    return -1;
}

/* SDL's virtual pads carry no PS3/PS4/PS5 identity; input_host_win32.c reads
   this in its test build only. */
static void set_pad_type(const char *type)
{
#ifdef _WIN32
    _putenv_s("RECOMP_TEST_PAD_TYPE", type);
#else
    setenv("RECOMP_TEST_PAD_TYPE", type, 1);
#endif
}

static uint32_t rumbled[2];

static bool SDLCALL record_rumble(void *userdata, Uint16 low, Uint16 high)
{
    rumbled[(uintptr_t)userdata] = (uint32_t)low << 16 | high;
    return true;
}

/* Another thread gets no input and cannot rumble, but reads the copied names. */
static int SDLCALL other_thread(void *unused)
{
    (void)unused;
    RecompInputGamepad pad;
    char name[RECOMP_INPUT_PAD_NAME_MAX];
    recomp_input_host_set_vibration(1u, 0x1111u, 0x2222u);
    return !recomp_input_host_sample(1u, &pad) && recomp_input_host_take_press_on(1u) < 0 &&
        recomp_input_host_pad_connected(1u) && recomp_input_host_pad_name(1u, name) &&
        strcmp(name, "Second Pad") == 0 && rumbled[1] == 0u;
}

/* Before any sample, rumble and pad presses from a thread claim nothing. */
static int SDLCALL early_thread(void *unused)
{
    (void)unused;
    recomp_input_host_set_vibration(0u, 0x1111u, 0x2222u);
    return recomp_input_host_take_press(true) < 0 && recomp_input_host_take_press_on(0u) < 0;
}

static SDL_Joystick *attach(uintptr_t index, SDL_JoystickID *id)
{
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.userdata = (void *)index;
    desc.name = index == 0u ? "First Pad" : "Second Pad";
    desc.vendor_id = index == 0u ? 0x045e : 0x054c; /* an Xbox pad, then a DualSense */
    desc.product_id = index == 0u ? 0x028e : 0x0ce6;
    desc.Rumble = record_rumble;
    *id = SDL_AttachVirtualJoystick(&desc);
    return *id != 0 ? SDL_OpenJoystick(*id) : NULL;
}

/* The settings files rebind.cpp loads, as Rebind or a player writes them.
   Space (in any case) is A, F5 is Start and S is X. The keys those had press
   nothing, and Y, which had S, has no key. "bogus" names no button and F10 and
   F11 cannot be bound, so they are skipped without losing the entries after them.
   The pad file gives B the right trigger, which leaves R Trigger with none;
   Start keeps its own button, as Nope names none. "" leaves Y with no button
   and keeps its default from coming back. */
static void load_settings_file(const char *variable, const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    if (file != NULL) {
        fputs(text, file);
        fclose(file);
    }
#ifdef _WIN32
    _putenv_s(variable, path);
#else
    setenv(variable, path, 1);
#endif
}
static int keymap(void)
{
    RecompInputGamepad pad, keys;
    load_settings_file("RECOMP_KEYBOARD_SETTINGS", "input-host-test-keyboard.json",
        "{\"a\": \"space\", \"bogus\": \"Q\", \"start\": \"F5\", \"x\": \"S\", \"up\": \"F10\", \"down\": \"F11\"}");
    load_settings_file("RECOMP_CONTROLLER_SETTINGS", "input-host-test-controller.json",
        "{\"b\": \"RT\", \"start\": \"Nope\", \"y\": \"\"}");
    recomp_rebind_load();
    remove("input-host-test-keyboard.json");
    remove("input-host-test-controller.json");
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_A, false) == 0x20 &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_Y, false) == -1);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_B, true) == pad_source("RT") &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_RTRIG, true) == -1 &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_START, true) == pad_source("Start"));
    CHECK(pad_source("Y") >= 0 && recomp_input_host_bound(RECOMP_INPUT_BIND_Y, true) == -1);
    CHECK(strcmp(recomp_input_host_source_name(false, 0x74), "F5") == 0 &&
          strcmp(recomp_input_host_source_name(false, 'Q'), "Q") == 0 &&
          recomp_input_host_source_name(false, 0x79) == NULL); /* F10 */
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_UP, false) == 0x26 &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_DOWN, false) == 0x28);
    /* A key binding swaps with the key that had it; its default gives it back. */
    recomp_input_host_bind(RECOMP_INPUT_BIND_B, false, 'Q');
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_B, false) == 'Q' &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_WHITE, false) == 'X');
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('Q', true);
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    CHECK(recomp_input_host_take_press(false) == 'Q' && recomp_input_host_take_press(false) == -1);
    recomp_input_host_bind(RECOMP_INPUT_BIND_B, false, -1);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_B, false) == 'X' &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_WHITE, false) == 'Q');
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event(0x0du, true);
    recomp_input_keyboard_event('S', true);
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u && (pad.buttons & 0x0010u) == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    recomp_input_keyboard_event(0x20u, true);
    recomp_input_keyboard_event(0x74u, true);
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu && (pad.buttons & 0x0010u) != 0u);
    /* What the free camera leaves out while it flies. */
    recomp_input_host_keyboard_buttons(&keys);
    CHECK(keys.buttons == 0x0010u && keys.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(keys.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && keys.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    CHECK(keys.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    /* Keyboard player port assignment: moving the keyboard to P2 drives port 1
       while port 0 still returns a zeroed successful sample without a host pad. */
    recomp_input_keyboard_reset();
    recomp_input_host_bind(RECOMP_INPUT_BIND_A, false, -1);
    recomp_input_host_set_keyboard_port(1u);
    CHECK(recomp_input_host_keyboard_port() == 1u);
    recomp_input_host_set_keyboard_port(99u);
    CHECK(recomp_input_host_keyboard_port() == 1u);
    recomp_input_keyboard_event('Z', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.buttons == 0u &&
          pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(recomp_input_host_prompt_mode() == RECOMP_INPUT_PROMPT_KEYBOARD);
    /* Nonzero-first polling (as the free camera does) must not lag key transitions. */
    recomp_input_keyboard_event('Z', false);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_input_keyboard_event('Z', true);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    /* A key event between port 0 and kb_port is visible immediately on kb_port. */
    recomp_input_keyboard_event('Z', false);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_input_keyboard_event('Z', true);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    /* A quick tap before port 0 is still delivered to kb_port in the same pass. */
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    recomp_input_host_set_keyboard_port(0u);
    CHECK(recomp_input_host_sample(0u, &pad) &&
          recomp_input_host_sample(1u, &pad) == recomp_input_host_pad_connected(1u));
    /* Text capture (lobby chat) suppresses gamepad buttons, host hotkeys and
       rebind presses while typing, invalidates multi-port snapshots, and
       swallows still-held keys (such as Enter=Start on post) until release. */
    recomp_input_host_bind(RECOMP_INPUT_BIND_START, false, -1); /* restore Enter */
    recomp_input_host_bind(RECOMP_INPUT_BIND_X, false, -1);     /* restore A */
    recomp_input_host_bind(RECOMP_INPUT_BIND_Y, false, -1);     /* restore S */
    recomp_input_keyboard_reset();
    recomp_input_keyboard_want_text(true);
    recomp_input_keyboard_event(0x0du, true); /* Enter = Start */
    recomp_input_keyboard_event('S', true);   /* S = Y */
    recomp_input_keyboard_event('P', true);   /* P = scene freeze host key */
    recomp_input_keyboard_event(0x72u, true); /* F3 = perf overlay host key */
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    recomp_input_host_keyboard_buttons(&keys);
    CHECK(keys.buttons == 0u && keys.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    CHECK(!recomp_input_host_key(RECOMP_INPUT_HOST_KEY_RETURN));
    CHECK(!recomp_input_host_key(RECOMP_INPUT_HOST_KEY_P));
    CHECK(!recomp_input_host_key(RECOMP_INPUT_HOST_KEY_F3));
    CHECK(recomp_input_host_take_press(false) == -1);
    /* A tap completed before closing chat must not leak after text capture ends,
       and keys still held on Enter/Esc must stay swallowed until released. */
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    recomp_input_keyboard_want_text(false);
    CHECK(!recomp_input_host_key(RECOMP_INPUT_HOST_KEY_RETURN));
    CHECK(recomp_input_host_take_press(false) == -1);
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u &&
          pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    /* Still held on a second frame after posting: still swallowed. */
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0u);
    CHECK(!recomp_input_host_key(RECOMP_INPUT_HOST_KEY_RETURN));
    /* Releasing Enter and pressing it again works normally. */
    recomp_input_keyboard_event(0x0du, false);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.buttons == 0u);
    recomp_input_keyboard_event(0x0du, true);
    CHECK(recomp_input_host_sample(0u, &pad) && (pad.buttons & 0x0010u) != 0u);
    CHECK(recomp_input_host_key(RECOMP_INPUT_HOST_KEY_RETURN));
    recomp_input_keyboard_reset();
    /* Enabling text capture between port 0 and a nonzero kb_port must drop stale keys. */
    recomp_input_host_set_keyboard_port(1u);
    recomp_input_keyboard_event('Z', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_input_keyboard_want_text(true);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_input_keyboard_want_text(false);
    recomp_input_keyboard_reset();
    recomp_input_host_set_keyboard_port(0u);
    puts("input host keymap: ok");
    return 0;
}

static char *read_whole(const char *path)
{
    static char text[4096];
    FILE *file = fopen(path, "rb");
    size_t n = file != NULL ? fread(text, 1u, sizeof text - 1u, file) : 0u;
    if (file != NULL) fclose(file);
    text[n] = '\0';
    return text;
}

/* Per-controller sets in private/controller.json: loading, falling back to the
   shared set, and saving what loads. */
static int pad_sets(void)
{
    char id[RECOMP_INPUT_PAD_ID_MAX];
    const char *keyboard = "input-host-test-keyboard.json", *controller = "input-host-test-controller.json";
    const int a = pad_source("A"), x = pad_source("X"), rt = pad_source("RT");
    /* An old file, with nothing for models, is the shared set alone. */
    load_settings_file("RECOMP_KEYBOARD_SETTINGS", keyboard, "{}");
    load_settings_file("RECOMP_CONTROLLER_SETTINGS", controller, "{\"b\": \"RT\"}");
    recomp_rebind_load();
    CHECK(!recomp_input_host_pad_set_id(0u, id) && id[0] == '\0');
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_B, true) == rt);
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_B, "054c:0ce6") == rt && recomp_input_host_pad_bound(RECOMP_INPUT_BIND_B, NULL) == rt);

    /* A model's set starts from the shared one; a button it gives takes its source from the button that had it. */
    load_settings_file("RECOMP_CONTROLLER_SETTINGS", controller,
        "{\"b\": \"RT\", \"controllers\": {\"054c:0ce6\": {\"a\": \"X\", \"start\": \"Nope\"}, \"1234:5678\": \"x\", \"\": {\"a\": \"Y\"}}}");
    recomp_rebind_load();
    CHECK(recomp_input_host_pad_set_id(0u, id) && strcmp(id, "054c:0ce6") == 0 && !recomp_input_host_pad_set_id(1u, id));
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "054c:0ce6") == x);
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_X, "054c:0ce6") == -1);
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_B, "054c:0ce6") == rt);
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_START, "054c:0ce6") == pad_source("Start"));
    /* Other models and the shared set keep theirs. */
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "045e:028e") == a && recomp_input_host_bound(RECOMP_INPUT_BIND_A, true) == a);

    /* Editing the shared set reaches a model with no set of its own, not one with its own. */
    recomp_input_host_bind(RECOMP_INPUT_BIND_START, true, pad_source("LT"));
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_START, "045e:028e") == pad_source("LT") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_START, NULL) == pad_source("LT") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_START, "054c:0ce6") == pad_source("Start"));
    CHECK(strcmp(recomp_rebind_name(RECOMP_INPUT_BIND_START, RECOMP_REBIND_ALL), "LT") == 0 &&
          recomp_rebind_name(RECOMP_INPUT_BIND_START, 1u) == NULL); /* no pad on port 0 here */
    /* Default on All Controllers gives the shared set the built-in defaults; a model's own set stays. */
    recomp_rebind_reset(RECOMP_REBIND_ALL);
    RecompInputGamepad idle = {0};
    recomp_rebind_filter(0u, &idle);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_START, true) == pad_source("Start") &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_B, true) == pad_source("B") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_START, "045e:028e") == pad_source("Start") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "054c:0ce6") == x);

    /* Binding on a model edits its own set, and swaps as the shared one does. */
    CHECK(recomp_input_host_pad_bind(RECOMP_INPUT_BIND_Y, "045e:028e", pad_source("LB")));
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_Y, "045e:028e") == pad_source("LB") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_WHITE, "045e:028e") == pad_source("Y") &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_Y, true) == pad_source("Y"));
    CHECK(!recomp_input_host_pad_bind(RECOMP_INPUT_BIND_Y, "", pad_source("LB")));
    /* A source nothing is named for binds nothing and makes no set. */
    CHECK(!recomp_input_host_pad_bind(RECOMP_INPUT_BIND_Y, "1111:2222", 9999) && recomp_input_host_pad_bound(RECOMP_INPUT_BIND_Y, "1111:2222") == pad_source("Y"));
    for (unsigned i = 0u; recomp_input_host_pad_set_id(i, id); ++i) CHECK(strcmp(id, "1111:2222") != 0);

    /* Saving writes the shared set, then each model; loading that back after a reset gives the same sets. */
    recomp_rebind_reset(0u);
    RecompInputGamepad pad;
    recomp_rebind_filter(0u, &pad);
    recomp_rebind_save();
    const char *saved = read_whole(controller);
    CHECK(strstr(saved, "\"controllers\": {") != NULL && strstr(saved, "\"045e:028e\": {") != NULL &&
          strstr(saved, "\"054c:0ce6\": {") != NULL);
    recomp_input_host_pad_reset("054c:0ce6");
    recomp_input_host_pad_reset("045e:028e");
    CHECK(!recomp_input_host_pad_set_id(0u, id));
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "054c:0ce6") == a);
    recomp_rebind_load();
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "054c:0ce6") == x &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_X, "054c:0ce6") == -1 &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_Y, "045e:028e") == pad_source("LB") &&
          recomp_input_host_pad_bound(RECOMP_INPUT_BIND_WHITE, "045e:028e") == pad_source("Y"));
    /* More models than a fixed table would hold each keep their own set. */
    for (unsigned i = 0u; i < 40u; ++i) {
        char model[RECOMP_INPUT_PAD_ID_MAX];
        snprintf(model, sizeof model, "9999:%04u", i);
        CHECK(recomp_input_host_pad_bind(RECOMP_INPUT_BIND_A, model, pad_source("LT")));
    }
    CHECK(recomp_input_host_pad_bound(RECOMP_INPUT_BIND_A, "9999:0039") == pad_source("LT"));
    for (unsigned i = 0u; i < 40u; ++i) {
        char model[RECOMP_INPUT_PAD_ID_MAX];
        snprintf(model, sizeof model, "9999:%04u", i);
        recomp_input_host_pad_reset(model);
    }
    /* A model with no set saves none: the file is the old shape again. */
    recomp_input_host_pad_reset("054c:0ce6");
    recomp_input_host_pad_reset("045e:028e");
    recomp_rebind_reset(0u);
    recomp_rebind_filter(0u, &pad);
    recomp_rebind_save();
    CHECK(strstr(read_whole(controller), "controllers") == NULL);
    remove(keyboard);
    remove(controller);
    puts("input host pad sets: ok");
    return 0;
}

static bool fight_rebind_flag = true;
static bool fight_rebind_predicate(void) { return fight_rebind_flag; }

/* The keyboard's menu keys: A and B outside fights, from the file or from A's and B's keys. */
static int menu_keys(void)
{
    RecompInputGamepad pad;
    const char *keyboard = "input-host-menus-keyboard.json", *controller = "input-host-menus-controller.json";
    load_settings_file("RECOMP_CONTROLLER_SETTINGS", controller, "{}");
    /* A file from before the menu keys gives them A's and B's keys. */
    load_settings_file("RECOMP_KEYBOARD_SETTINGS", keyboard, "{\"a\": \"D\"}");
    recomp_rebind_load();
    CHECK(recomp_input_host_menu_key(RECOMP_INPUT_MENU_CONFIRM) == 'D' &&
          recomp_input_host_menu_key(RECOMP_INPUT_MENU_CANCEL) == 'X');
    /* A newer file names them; the menus' Confirm may be a fight's Kick. */
    load_settings_file("RECOMP_KEYBOARD_SETTINGS", keyboard, "{\"a\": \"D\", \"confirm\": \"X\", \"cancel\": \"Esc\"}");
    recomp_rebind_load();
    CHECK(recomp_input_host_menu_key(RECOMP_INPUT_MENU_CONFIRM) == 'X' &&
          recomp_input_host_menu_key(RECOMP_INPUT_MENU_CANCEL) == 0x1b &&
          recomp_input_host_bound(RECOMP_INPUT_BIND_B, false) == 'X' && recomp_input_bindings_key_bound(0x1b));
    recomp_input_host_set_pad_rebind_predicate(fight_rebind_predicate);
    /* In menus A's key D does nothing; X confirms and Esc cancels. */
    fight_rebind_flag = false;
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('D', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_input_keyboard_event('X', true);
    recomp_input_keyboard_event(0x1b, true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu &&
          pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    /* In a fight the bindings apply: D is F+P (A) and X is Kick (B); X, held across the
       change, presses nothing until released. */
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('X', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    fight_rebind_flag = true;
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u &&
          pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    recomp_input_keyboard_event('D', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu &&
          pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    recomp_input_keyboard_event('X', false);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    recomp_input_keyboard_event('X', true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    /* Saving writes them; the keyboard's Default gives them Z and X again. */
    recomp_rebind_reset(0u);
    recomp_rebind_filter(0u, &pad);
    CHECK(recomp_input_host_menu_key(RECOMP_INPUT_MENU_CONFIRM) == 'Z' &&
          recomp_input_host_menu_key(RECOMP_INPUT_MENU_CANCEL) == 'X');
    recomp_rebind_save();
    CHECK(strstr(read_whole(keyboard), "\"confirm\": \"Z\"") != NULL &&
          strstr(read_whole(keyboard), "\"cancel\": \"X\"") != NULL);
    /* Pads have no menu keys to listen for. */
    recomp_rebind_listen(RECOMP_REBIND_MENU, 1u);
    CHECK(recomp_rebind_name(RECOMP_REBIND_MENU, 1u) == NULL);
    recomp_input_host_set_pad_rebind_predicate(NULL);
    recomp_input_keyboard_reset();
    remove(keyboard);
    remove(controller);
    puts("input host menu keys: ok");
    return 0;
}

static void disable_physical_pads(void)
{
    /* Only virtual gamepads may be visible to the tests. */
    const char *drivers[] = {SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_RAWINPUT,
        SDL_HINT_XINPUT_ENABLED, SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_DIRECTINPUT,
        SDL_HINT_JOYSTICK_GAMEINPUT};
    for (size_t i = 0; i < sizeof drivers / sizeof drivers[0]; ++i) SDL_SetHint(drivers[i], "0");
}

int main(int argc, char **argv)
{
    disable_physical_pads();
    if (argc > 1) return strcmp(argv[1], "sets") == 0 ? pad_sets() : strcmp(argv[1], "menus") == 0 ? menu_keys() : keymap();
    uint8_t keys[RECOMP_INPUT_KEY_COUNT];
    recomp_input_keyboard_reset();
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['Z'] == 1u); /* A tap completed between guest polls. */
    recomp_input_keyboard_sample(keys);
    CHECK(keys['Z'] == 0u);
    recomp_input_keyboard_event('A', true);
    recomp_input_keyboard_event('S', true);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['A'] && keys['S']);
    recomp_input_keyboard_sample(keys);
    CHECK(keys['A'] && keys['S']);
    recomp_input_keyboard_event('A', true); /* Typematic is not another press. */
    recomp_input_keyboard_event('A', false);
    recomp_input_keyboard_sample(keys);
    CHECK(!keys['A'] && keys['S']);
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    recomp_input_keyboard_reset(); /* Focus loss cancels held and pending keys. */
    recomp_input_keyboard_event(RECOMP_INPUT_KEY_COUNT, true);
    recomp_input_keyboard_sample(keys);
    for (uint32_t i = 0; i < RECOMP_INPUT_KEY_COUNT; ++i) CHECK(!keys[i]);

    /* Text capture hides keys from gamepad sampling while preserving poll_key()
       for chat/voice hotkeys, and swallows held keys on exit until release. */
    const uint32_t gen_before = recomp_input_keyboard_generation();
    recomp_input_keyboard_want_text(true);
    CHECK(recomp_input_keyboard_generation() != gen_before);
    recomp_input_keyboard_event(0x0du, true);
    recomp_input_keyboard_event(0x77u, true);
    recomp_input_keyboard_sample(keys);
    CHECK(!keys[0x0du] && !keys[0x77u]);
    CHECK(recomp_input_keyboard_poll_key(0x0du) && recomp_input_keyboard_poll_key(0x77u));
    recomp_input_keyboard_event('Z', true);
    recomp_input_keyboard_event('Z', false);
    const uint32_t gen_during = recomp_input_keyboard_generation();
    recomp_input_keyboard_want_text(false);
    CHECK(recomp_input_keyboard_generation() != gen_during);
    recomp_input_keyboard_sample(keys);
    CHECK(!keys[0x0du] && !keys[0x77u] && !keys['Z']);
    CHECK(recomp_input_keyboard_poll_key(0x0du) && recomp_input_keyboard_poll_key(0x77u));
    recomp_input_keyboard_event(0x0du, false);
    recomp_input_keyboard_event(0x0du, true);
    recomp_input_keyboard_sample(keys);
    CHECK(keys[0x0du] == 1u && !keys[0x77u]);
    recomp_input_keyboard_reset();
    /* Independent hotkey polling must observe both held keys and <1-frame taps
       even when sample_keyboard() never ran (controller on a nonzero port). */
    recomp_input_keyboard_event('T', true);
    CHECK(recomp_input_keyboard_poll_key('T'));
    recomp_input_keyboard_event('T', false);
    CHECK(!recomp_input_keyboard_poll_key('T'));
    recomp_input_keyboard_event('T', true);
    recomp_input_keyboard_event('T', false);
    CHECK(recomp_input_keyboard_poll_key('T'));
    CHECK(!recomp_input_keyboard_poll_key('T'));
    /* Tapping a hotkey during text capture must not linger after text capture ends. */
    recomp_input_keyboard_want_text(true);
    recomp_input_keyboard_event(0x76u, true);
    recomp_input_keyboard_event(0x76u, false);
    recomp_input_keyboard_want_text(false);
    CHECK(!recomp_input_keyboard_poll_key(0x76u));
    recomp_input_keyboard_event('T', true);
    recomp_input_keyboard_sample(keys);
    recomp_input_keyboard_reset();
    CHECK(!recomp_input_keyboard_poll_key('T'));

    CHECK(SDL_Init(SDL_INIT_GAMEPAD));

    SDL_JoystickID first_id, second_id;
    SDL_Joystick *first = attach(0u, &first_id);
    CHECK(first != NULL);

    SDL_Thread *early = SDL_CreateThread(early_thread, "early", NULL);
    int early_ok = 0;
    CHECK(early != NULL);
    SDL_WaitThread(early, &early_ok);
    CHECK(early_ok);
    RecompInputGamepad pad;
    /* SDL discards the first jump of an axis that starts at an extreme (triggers).
       This first sample claims the pads, whatever the thread above asked. */
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(!recomp_input_host_sample(1u, &pad));
    CHECK(recomp_input_host_pad_connected(0u) && !recomp_input_host_pad_connected(1u));
    char name[RECOMP_INPUT_PAD_NAME_MAX];
    CHECK(recomp_input_host_pad_name(0u, name) && strcmp(name, "First Pad") == 0);
    CHECK(!recomp_input_host_pad_name(1u, name) && name[0] == '\0');
    CHECK(!recomp_input_host_pad_name(RECOMP_INPUT_PORT_COUNT, name));
    char id[RECOMP_INPUT_PAD_ID_MAX];
    CHECK(recomp_input_host_pad_id(0u, id) && strcmp(id, "045e:028e") == 0 && !recomp_input_host_pad_id(1u, id));

    /* A PlayStation pad shows its own button names; the settings files and
       the binding calls keep the Xbox ones. */
    set_pad_type("xbox");
    CHECK(!recomp_input_host_playstation_pad());
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("A")), "A") == 0);
    set_pad_type("ps3");
    CHECK(recomp_input_host_playstation_pad());
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("Back")), "Select") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("Start")), "Start") == 0);
    set_pad_type("ps4");
    CHECK(recomp_input_host_playstation_pad());
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("A")), "Cross") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("B")), "Circle") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("X")), "Square") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("Y")), "Triangle") == 0);
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("LB")), "L1") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("RB")), "R1") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("LT")), "L2") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("RT")), "R2") == 0);
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("Back")), "Share") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("Start")), "Options") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("LS")), "L3") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("RS")), "R3") == 0);
    CHECK(strcmp(recomp_input_host_binding_label(RECOMP_INPUT_BIND_A), "Cross") == 0);
    /* A port names buttons by its own pad: port 1 has none, so it keeps A. */
    CHECK(strcmp(recomp_input_host_port_source_label(0u, pad_source("A")), "Cross") == 0 &&
        strcmp(recomp_input_host_port_source_label(1u, pad_source("A")), "A") == 0 &&
        strcmp(recomp_input_host_port_source_label(RECOMP_INPUT_PORT_COUNT, pad_source("A")), "A") == 0);
    CHECK(recomp_input_host_source(true, "Cross") == -1 &&
        recomp_input_host_source(true, "A") == pad_source("A"));
    set_pad_type("ps5");
    CHECK(strcmp(recomp_input_host_source_label(true, pad_source("Back")), "Create") == 0 &&
        strcmp(recomp_input_host_source_label(true, pad_source("Start")), "Options") == 0);
    set_pad_type("xbox");
    CHECK(strcmp(recomp_input_host_binding_label(RECOMP_INPUT_BIND_A), "A") == 0);

    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_NORTH, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_START, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_LEFTY, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(first, SDL_GAMEPAD_AXIS_RIGHTX, 1000);

    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0x0014u); /* START | DPAD_LEFT */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_Y] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] == 0u);
    CHECK(pad.thumb_ly == 32767); /* stick up is positive, as in XInput */
    CHECK(pad.thumb_rx == 1000);
    CHECK(pad.thumb_ry == 0);

    /* A second pad takes port 1 and gets its own input and rumble. It covers
       the mappings the first pad leaves unpressed. */
    SDL_Joystick *second = attach(1u, &second_id);
    CHECK(second != NULL);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_BACK, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_LEFT_STICK, true);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFTX, -1000);
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_RIGHTY, 2000);
    CHECK(recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualAxis(second, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0x0060u); /* BACK | LEFT_THUMB */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] == 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] == 0xffu);
    CHECK(pad.thumb_lx == -1000 && pad.thumb_ry == -2000);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_LEFT_STICK, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.buttons == 0x00a0u); /* BACK | RIGHT_THUMB */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);

    /* The Rebind screen hears a fresh press on any pad, once. */
    (void)recomp_input_host_take_press(true); /* what is already held */
    CHECK(recomp_input_host_take_press(true) == -1);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(recomp_input_host_take_press(true) == -1);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(recomp_input_host_take_press(true) == pad_source("RB"));
    CHECK(recomp_input_host_take_press(true) == -1);
    /* B takes RB, and Black, which had RB, takes B's old East. */
    recomp_input_host_bind(RECOMP_INPUT_BIND_B, true, pad_source("RB"));
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_BLACK, true) == pad_source("B"));
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0xffu);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, false);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0u);
    recomp_input_host_bind(RECOMP_INPUT_BIND_B, true, -1); /* the default again */
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_BLACK] == 0xffu);
    /* A trigger pulled past halfway presses a digital button. */
    recomp_input_host_bind(RECOMP_INPUT_BIND_START, true, pad_source("LT"));
    CHECK(recomp_input_host_sample(1u, &pad) && (pad.buttons & 0x0010u) != 0u);
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_LTRIG] == 0u);
    recomp_input_host_bind(RECOMP_INPUT_BIND_START, true, -1);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_LTRIG, true) == pad_source("LT"));
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, true);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.buttons == 0x00a0u);

    recomp_input_host_set_vibration(1u, 0x1234u, 0x5678u);
    CHECK(rumbled[1] == 0x12345678u && rumbled[0] == 0u);
    recomp_input_host_stop_vibration();
    CHECK(rumbled[1] == 0u);
    SDL_Thread *thread = SDL_CreateThread(other_thread, "other", NULL);
    int other_ok = 0;
    CHECK(thread != NULL);
    SDL_WaitThread(thread, &other_ok);
    CHECK(other_ok);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.buttons == 0x00a0u); /* the owner still samples */

    /* Each pad uses its model's set, or the shared one. West is X on both pads;
       the second pad's model (a DualSense) gives it to A, and the first's model
       has no set. The press is the same, so only the set differs. */
    CHECK(recomp_input_host_pad_id(1u, id) && strcmp(id, "054c:0ce6") == 0);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_WEST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu);
    CHECK(recomp_input_host_pad_bind(RECOMP_INPUT_BIND_A, "054c:0ce6", pad_source("X")));
    CHECK(recomp_input_host_sample(0u, &pad)); /* the first pad still has South down: A */
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_A, true) == pad_source("A")); /* the shared set is untouched */
    /* Menu labels always show the default pad confirm/start button, even when rebound in fights. */
    set_pad_type("ps4");
    recomp_input_host_bind(RECOMP_INPUT_BIND_A, true, pad_source("X"));
    CHECK(strcmp(recomp_input_host_binding_label(RECOMP_INPUT_BIND_A), "Cross") == 0);
    set_pad_type("xbox");
    CHECK(strcmp(recomp_input_host_binding_label(RECOMP_INPUT_BIND_A), "A") == 0);
    recomp_input_host_bind(RECOMP_INPUT_BIND_A, true, -1);

    /* Fight-scoped pad rebind predicate: outside fights both shared and per-model pad
       rebinds fall back to default 1:1 Xbox buttons, while held rebound buttons are
       masked across the transition until released so pausing/unpausing never fires a
       spurious press under the other mapping. Unrebound buttons stay live. */
    recomp_input_host_set_pad_rebind_predicate(fight_rebind_predicate);
    fight_rebind_flag = false;
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_WEST, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    CHECK(recomp_input_host_sample(0u, &pad) && recomp_input_host_sample(1u, &pad));
    /* Port 1 ("054c:0ce6") has A <- X (and X <- A) in its model set. Outside a fight,
       West still sends X and South still sends A. */
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK((pad.buttons & 0x0004u) != 0u);
    /* Entering a fight while West (rebound) and D-pad Left (unrebound) are held masks
       West until released, while D-pad Left stays active. */
    fight_rebind_flag = true;
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    CHECK((pad.buttons & 0x0004u) != 0u);
    /* Releasing West unmasks it; pressing West again in the fight sends A (its fight rebind). */
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    CHECK(recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    /* Leaving the fight (e.g. pause menu) while West is held masks West until released,
       preventing a spurious X press in menus. */
    fight_rebind_flag = false;
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0u);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    CHECK(recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    /* Restore predicate and buttons for the rest of the test. */
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_DPAD_LEFT, false);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, true);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_WEST, true);
    recomp_input_host_set_pad_rebind_predicate(NULL);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    CHECK(recomp_input_host_sample(1u, &pad));
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    /* Unplugged and plugged in again, the pad finds its set at once. */
    SDL_CloseJoystick(second);
    CHECK(SDL_DetachVirtualJoystick(second_id));
    CHECK(!recomp_input_host_sample(1u, &pad) && !recomp_input_host_pad_id(1u, id));
    second = attach(1u, &second_id);
    CHECK(second != NULL);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, true);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    /* Default drops the set: the shared one answers. */
    recomp_input_host_pad_reset("054c:0ce6");
    CHECK(recomp_input_host_sample(1u, &pad));
    CHECK(pad.analog_buttons[RECOMP_INPUT_ANALOG_X] == 0xffu && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_WEST, false);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_WEST, false);
    /* All Controllers: listening takes a press on any pad into the shared set, which the first pad
       (a model with no set) follows at once; Default puts the defaults back. */
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    recomp_rebind_listen(RECOMP_INPUT_BIND_A, RECOMP_REBIND_ALL);
    CHECK(recomp_rebind_listening());
    recomp_rebind_filter(0u, &pad); /* the call that arms it */
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_MISC1, true);
    CHECK(recomp_input_host_sample(0u, &pad));
    recomp_rebind_filter(0u, &pad);
    CHECK(!recomp_rebind_listening() && recomp_input_host_bound(RECOMP_INPUT_BIND_A, true) == pad_source("Misc"));
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0xffu);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_MISC1, false);
    CHECK(recomp_input_host_sample(0u, &pad));
    recomp_rebind_filter(0u, &pad); /* settled */
    recomp_rebind_reset(RECOMP_REBIND_ALL);
    recomp_rebind_filter(0u, &pad);
    CHECK(recomp_input_host_bound(RECOMP_INPUT_BIND_A, true) == pad_source("A"));
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_MISC1, true);
    CHECK(recomp_input_host_sample(0u, &pad) && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_MISC1, false);
    SDL_SetJoystickVirtualButton(first, SDL_GAMEPAD_BUTTON_SOUTH, true);
    /* The replugged pad starts with nothing pressed; give it what the rest of the test left on the second. */
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_BACK, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true);
    SDL_SetJoystickVirtualButton(second, SDL_GAMEPAD_BUTTON_EAST, true);

    /* Removing port 0's pad leaves port 1 in place. Port 0 still answers, neutral,
       even when the keyboard is assigned to another port, so stale buttons never linger. */
    recomp_input_host_set_keyboard_port(1u);
    SDL_CloseJoystick(first);
    CHECK(SDL_DetachVirtualJoystick(first_id));
    CHECK(recomp_input_host_sample(0u, &pad));
    CHECK(pad.buttons == 0u && pad.analog_buttons[RECOMP_INPUT_ANALOG_A] == 0u);
    CHECK(pad.thumb_ly == 0 && pad.analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] == 0u);
    CHECK(!recomp_input_host_pad_connected(0u) && recomp_input_host_pad_connected(1u));
    CHECK(!recomp_input_host_pad_name(0u, name) && recomp_input_host_pad_name(1u, name) && strcmp(name, "Second Pad") == 0);
    CHECK(recomp_input_host_sample(1u, &pad) && pad.buttons == 0x00a0u);
    recomp_input_host_set_keyboard_port(0u);

    SDL_CloseJoystick(second);
    CHECK(SDL_DetachVirtualJoystick(second_id));
    CHECK(!recomp_input_host_sample(1u, &pad));
    puts("input host SDL mapping: ok");
    return 0;
}
