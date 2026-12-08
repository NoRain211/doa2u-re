/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera.h"
#include "free_camera_adapter.h"
#include "d3d8_adapter.h"
#include "fiber_adapter.h"
#include "input_host_win32.h"
#include "input_pulse_source.h"
#include "overlay_text.h"
#include "scene_freeze_adapter.h"
#include "screenshot.h"
#include "free_camera_input.h"
#include "free_camera_object.h"
#include "runtime.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The adapter's neighbours, faked: the freeze, the input host, the frame
   counter and the game's camera build. */
RecompRuntime recomp_runtime;
static uint32_t frame;
static uint8_t mock_mode_state = 5u; /* match state by default */
uint32_t recomp_d3d8_swap_counter(void) { return frame; }
void recomp_fiber_set_switch_hook(RecompFiberSwitchHook hook) { (void)hook; }
static RecompInputCaptureHook capture_hook;
void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook) { capture_hook = hook; }
static RecompInputGamepad key_buttons;
void recomp_input_host_keyboard_buttons(RecompInputGamepad *pressed) { *pressed = key_buttons; }
static uint32_t kb_port;
uint32_t recomp_input_host_keyboard_port(void) { return kb_port; }
static int b_key = 'X';
int recomp_input_host_bound(unsigned binding, bool pad) { return binding == RECOMP_INPUT_BIND_B && !pad ? b_key : -1; }
const char *recomp_input_host_source_name(bool pad, int source)
{
    static char name[2];
    name[0] = (char)source;
    return !pad && source >= 'A' && source <= 'Z' ? name : NULL;
}
static bool keys[RECOMP_INPUT_HOST_KEY_COUNT];
bool recomp_input_host_key(RecompInputHostKey key) { return keys[key]; }
bool recomp_input_host_playstation_pad(void) { return false; }
const char *recomp_input_host_binding_label(unsigned binding) { (void)binding; return NULL; }
static bool connected[RECOMP_INPUT_PORT_COUNT] = {true, true, true, true};
bool recomp_input_host_pad_connected(uint32_t port) { return connected[port]; }
bool recomp_input_host_mouse_drag(float *dx, float *dy) { *dx = *dy = 0.0f; return false; }
bool recomp_input_host_sample(uint32_t port, RecompInputGamepad *gamepad) { (void)port; memset(gamepad, 0, sizeof *gamepad); return true; }
static bool frozen, hidden;
static uint32_t kept;
void recomp_scene_freeze_set(bool on) { frozen = on; }
bool recomp_scene_freeze_active(void) { return frozen; }
void recomp_scene_freeze_set_overlay_hidden(bool on) { hidden = on; }
bool recomp_scene_freeze_overlay_hidden(void) { return hidden; }
void recomp_scene_freeze_keep(uint32_t function) { kept = function; }
void recomp_scene_freeze_step(void) {}
static RecompSceneFreezeFrameHook frame_hook;
void recomp_scene_freeze_set_frame_hook(RecompSceneFreezeFrameHook hook) { frame_hook = hook; }
bool recomp_scene_freeze_switch(uint32_t outgoing, uint32_t target) { (void)outgoing; (void)target; return false; }
static unsigned shots;
void recomp_screenshot_request(void) { ++shots; }
static unsigned builds;
void sub_000399D0(void) { ++builds; }

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "free camera test failed: %s\n", what);
        ++failures;
    }
}

static bool near(float a, float b)
{
    return fabsf(a - b) < 1e-4f;
}

static unsigned exits;
static void pause_back(void) { ++exits; }

/* One camera build, as the game's camera task makes it. */
static void build(void)
{
    recomp_free_camera_lookup_manual(0x000399D0u)();
}
/* One pad and keyboard sample, as the input host makes it; game_pad is what
   the game is handed. */
static RecompInputGamepad game_pad;
static void sample(uint8_t back, uint16_t clicks)
{
    memset(&game_pad, 0, sizeof game_pad);
    game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] = back;
    capture_hook(0u, &game_pad, clicks);
}
static void sample_on(uint32_t port, uint8_t back)
{
    memset(&game_pad, 0, sizeof game_pad);
    game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] = back;
    capture_hook(port, &game_pad, 0u);
}

/* Photo mode: the pause menu's entry, F1, the right stick's click, Back,
   Escape, the test hook and the camera going away. */
static void photo_tests(void)
{
    putenv("RECOMP_FREE_CAMERA=1");
    putenv("RECOMP_FREE_CAMERA_PHOTO_EXIT_AT=100");
    check(!recomp_free_camera_available() && !recomp_free_camera_enter_photo(false, 0u), "no photo before install");
    check(recomp_free_camera_install(false) && capture_hook != NULL, "the camera installs offline");
    recomp_free_camera_set_photo_exit(pause_back);
    check(recomp_free_camera_available() && !recomp_free_camera_photo_active(), "available, not in photo mode");

    /* From the pause menu: freezes, hides the HUD, and Back returns to the pause menu. */
    check(recomp_free_camera_enter_photo(true, 0u) && recomp_free_camera_photo_active(), "enter from the pause menu");
    check(frozen && hidden && kept != 0u, "entry freezes the scene, hides the HUD and keeps the camera task");
    sample(0u, 0u);
    build();
    check(recomp_free_camera_photo_active() && exits == 0u, "a camera build without Back stays in photo mode");
    sample(0xffu, 0u);
    build();
    check(!recomp_free_camera_photo_active() && !frozen && !hidden && kept == 0u && exits == 1u,
        "Back leaves, thaws, shows the HUD and brings the pause menu back");
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u,
        "a Back still held after the leave stays from the pause menu");
    sample(0x10u, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u, "a Back easing off stays from the pause menu too");
    sample(0u, 0u);
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu, "a fresh Back reaches the game");
    sample(0u, 0u);
    build();
    check(exits == 1u, "the pause menu comes back once");

    /* From F1: not from the pause menu, so no pause menu; F1 again leaves. */
    keys[RECOMP_INPUT_HOST_KEY_F1] = true;
    sample(0u, 0u);
    check(recomp_free_camera_photo_active() && frozen && hidden, "F1 enters photo mode");
    sample(0u, 0u);
    check(recomp_free_camera_photo_active(), "a held F1 does not toggle again");
    keys[RECOMP_INPUT_HOST_KEY_F1] = false;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F1] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F1] = false;
    build();
    check(!recomp_free_camera_photo_active() && !frozen && exits == 1u, "a second F1 leaves, without the pause menu");
    sample(0u, 0u);

    /* The right stick's click toggles the same way. */
    sample(0u, 0x80u);
    check(recomp_free_camera_photo_active(), "R3 enters photo mode");
    sample(0u, 0u);
    sample(0u, 0x80u);
    build();
    check(!recomp_free_camera_photo_active(), "R3 again leaves");
    sample(0u, 0u);

    /* The key that presses B leaves too, though the camera leaves it out, and
       the keyboard's hint names it. */
    keys[RECOMP_INPUT_HOST_KEY_W] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_W] = false;
    RecompOverlayText shown;
    b_key = 'K';
    check(recomp_free_camera_enter_photo(false, 0u), "enter with B on K");
    recomp_overlay_take(&shown);
    check(strstr(shown.hint, "Z/X FOV") != NULL && strstr(shown.hint, "K or Esc leaves") != NULL,
        "the hint names a rebound B key and keeps both FOV keys");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    build();
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    check(!recomp_free_camera_photo_active() && !frozen, "Escape leaves with B on K");
    sample(0u, 0u);
    b_key = 'X';
    check(recomp_free_camera_enter_photo(false, 0u), "enter for the B key");
    recomp_overlay_take(&shown);
    check(strstr(shown.hint, "Z FOV") != NULL && strstr(shown.hint, "X or Esc leaves") != NULL,
        "the hint names X, which then no longer changes the FOV");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0xffu;
    sample(0xffu, 0u);
    build();
    check(!recomp_free_camera_photo_active(), "the B key leaves");
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u, "a B key still held stays from the game");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
    sample(0u, 0u);

    /* Escape leaves too. */
    check(recomp_free_camera_enter_photo(true, 0u), "enter again");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    check(!recomp_free_camera_photo_active() && exits == 2u, "Escape leaves to the pause menu");
    sample(0u, 0u);

    /* Taken up from pad 2: only pad 2 drives and leaves it, and port 0 is still. */
    check(recomp_free_camera_enter_photo(false, 2u), "enter from pad 2");
    sample(0xffu, 0u);
    build();
    check(recomp_free_camera_photo_active() && game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u,
        "port 0's B neither leaves nor reaches the game");
    sample_on(2u, 0xffu);
    build();
    check(!recomp_free_camera_photo_active(), "pad 2's B leaves");
    sample_on(2u, 0xffu);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u, "pad 2's held B stays from the game");
    sample_on(2u, 0u);
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu, "then port 0 reaches the game again");
    /* With pad 2 driving, the keyboard's B key (on port 0's sample) leaves too,
       and stays from the game while it is held. */
    check(recomp_free_camera_enter_photo(false, 2u), "enter from pad 2 for the B key");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0xffu;
    sample(0xffu, 0u);
    build();
    check(!recomp_free_camera_photo_active(), "the keyboard's B leaves while pad 2 drives");
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u, "a held B key stays from the game");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
    sample(0u, 0u);
    sample_on(2u, 0u);
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu, "then B reaches the game again");
    sample(0u, 0u);
    /* Pad 2 unplugged in photo mode: the keyboard on port 0 takes over and leaves. */
    check(recomp_free_camera_enter_photo(false, 2u), "enter from pad 2 to unplug it");
    connected[2] = false;
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    check(!recomp_free_camera_photo_active(), "Escape leaves after the driving pad is unplugged");
    connected[2] = true;
    sample(0u, 0u);

    /* A driving pad unplugged with B still down hands the camera back to port 0. */
    check(recomp_free_camera_enter_photo(false, 2u), "enter from pad 2 again");
    sample_on(2u, 0xffu);
    build();
    connected[2] = false;
    keys[RECOMP_INPUT_HOST_KEY_F1] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F1] = false;
    check(recomp_free_camera_photo_active(), "F1 on port 0 works once pad 2 is gone");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    connected[2] = true;
    sample(0u, 0u);

    /* Keyboard assigned to port 1: port 1's B key leaves photo mode while
       port 0 drives, port 0 keeps its own pad buttons unstripped, and port 1
       driving strips keyboard aliases without needing a physical pad on port 1. */
    kb_port = 1u;
    check(recomp_free_camera_enter_photo(false, 0u), "enter from port 0 with keyboard on port 1");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0xffu;
    sample_on(1u, 0xffu);
    build();
    check(!recomp_free_camera_photo_active(), "keyboard B on port 1 leaves while port 0 drives");
    sample_on(1u, 0xffu);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u, "held B key on port 1 stays from the game");
    sample(0xffu, 0u);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu, "port 0 B is not blocked by port 1 key hold");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
    sample_on(1u, 0u);
    sample_on(1u, 0xffu);
    check(game_pad.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0xffu, "port 1 B reaches the game after release");
    sample_on(1u, 0u);

    /* Port 0 driving with keyboard on port 1: keyboard X/Y aliases do not strip port 0's pad. */
    keys[RECOMP_INPUT_HOST_KEY_W] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_W] = false;
    check(recomp_free_camera_enter_photo(false, 0u), "enter from port 0 to check leave_out_keys");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_X] = 0xffu;
    memset(&game_pad, 0, sizeof game_pad);
    game_pad.analog_buttons[RECOMP_INPUT_ANALOG_X] = 0xffu;
    capture_hook(0u, &game_pad, 0u);
    recomp_free_camera_enter_photo(false, 0u);
    recomp_overlay_take(&shown);
    check(strstr(shown.hint, "Sticks fly") != NULL,
        "port 0 pad X is not stripped by keyboard X when keyboard is on port 1");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    sample(0u, 0u);

    /* Port 1 driving with keyboard on port 1 and no physical pad: stays on port 1
       and strips keyboard X/Y aliases so they do not act as pad buttons. */
    connected[1] = false;
    keys[RECOMP_INPUT_HOST_KEY_W] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_W] = false;
    check(recomp_free_camera_enter_photo(false, 1u), "enter from port 1 with keyboard on port 1");
    memset(&game_pad, 0, sizeof game_pad);
    game_pad.analog_buttons[RECOMP_INPUT_ANALOG_X] = 0xffu;
    capture_hook(1u, &game_pad, 0u);
    recomp_free_camera_enter_photo(false, 1u);
    recomp_overlay_take(&shown);
    check(strstr(shown.hint, "WASD fly") != NULL,
        "port 1 strips keyboard X alias when keyboard is on port 1");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_X] = 0u;
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0xffu;
    sample_on(1u, 0xffu);
    build();
    check(!recomp_free_camera_photo_active(), "port 1 keyboard B leaves when port 1 drives");
    key_buttons.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
    sample_on(1u, 0u);
    connected[1] = true;
    kb_port = 0u;

    /* RECOMP_FREE_CAMERA_PHOTO_EXIT_AT leaves at that presented frame. */
    check(recomp_free_camera_enter_photo(true, 0u), "enter for the test hook");
    frame = 99u;
    build();
    check(recomp_free_camera_photo_active(), "before the hook's frame");
    frame = 100u;
    build();
    build();
    check(!recomp_free_camera_photo_active() && exits == 3u, "the hook leaves at its frame");
    check(recomp_free_camera_enter_photo(false, 0u), "enter after the hook fired");
    frame = 500u;
    build();
    check(recomp_free_camera_photo_active(), "the hook fires only once");

    /* A 2D screen builds no camera: while a 3D build is fresh, the frozen frame
       waits for the build to run the exit hook; once builds stop, the frozen
       frame leaves without invoking the pause-reopen hook from the fiber. */
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    check(recomp_free_camera_photo_active(), "Back alone does not leave before a frame or build");
    frame = 502u;
    if (frame_hook != NULL) frame_hook(frame);
    check(recomp_free_camera_photo_active(), "a fresh 3D build lets the build handle photo exit");
    frame = 600u;
    check(frame_hook != NULL, "the freeze's frame hook is installed");
    if (frame_hook != NULL) frame_hook(frame);
    check(!recomp_free_camera_photo_active() && !frozen && !hidden && kept == 0u && exits == 3u,
        "with no camera build, the frozen frame leaves and thaws");
    sample(0u, 0u);
    check(recomp_free_camera_enter_photo(true, 0u), "enter from pause before stale exit");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    frame = 650u;
    if (frame_hook != NULL) frame_hook(frame);
    check(!recomp_free_camera_photo_active() && !frozen && exits == 3u,
        "stale frozen-frame exit does not call the pause-reopen hook");
    sample(0u, 0u);

    /* And photo mode is not entered there: no build for more than a few frames. */
    frame = 700u;
    const unsigned shots_before = shots;
    keys[RECOMP_INPUT_HOST_KEY_F1] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F1] = false;
    sample(0u, 0x80u);
    sample(0u, 0u);
    check(!recomp_free_camera_photo_active() && !frozen, "F1 and R3 do not enter photo mode on a 2D screen");
    keys[RECOMP_INPUT_HOST_KEY_F12] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F12] = false;
    check(shots == shots_before + 1u, "F12 still takes a screenshot there");
    build();
    sample(0u, 0x80u);
    check(recomp_free_camera_photo_active(), "R3 enters again once a camera is built");
    sample(0u, 0u);
    sample(0u, 0x80u);
    build();
    check(!recomp_free_camera_photo_active(), "and R3 leaves with a build");
    sample(0u, 0u);
    check(recomp_free_camera_enter_photo(false, 0u), "enter again for the camera going away");

    /* The camera going away takes photo mode with it. */
    recomp_free_camera_set_enabled(false);
    check(!recomp_free_camera_photo_active() && !frozen && !hidden && !recomp_free_camera_available(),
        "turning the camera off ends photo mode and thaws the scene");
    check(!recomp_free_camera_enter_photo(true, 0u), "no photo mode while the camera is off");
    recomp_free_camera_set_enabled(true);
    check(recomp_free_camera_enter_photo(true, 0u), "and back on");
    recomp_free_camera_set_online(true);
    check(!recomp_free_camera_photo_active() && !frozen && !recomp_free_camera_enter_photo(true, 0u),
        "a Live logon ends photo mode and refuses it");
    recomp_free_camera_set_online(false);

    /* Menus, title screen and non-fight states disable free camera and P freeze;
       only offline fight modes (g_game_mode_state == 5) allow them. */
    const uint8_t non_fight_states[] = {0u, 1u, 2u, 4u, 6u};
    for (unsigned i = 0u; i < sizeof non_fight_states / sizeof non_fight_states[0]; ++i) {
        mock_mode_state = non_fight_states[i];
        check(!recomp_free_camera_in_fight_mode(), "non-fight mode_state is not a fight mode");
        check(!recomp_free_camera_enter_photo(false, 0u), "enter_photo refused outside fight modes");
        keys[RECOMP_INPUT_HOST_KEY_F1] = true;
        sample(0u, 0u);
        keys[RECOMP_INPUT_HOST_KEY_F1] = false;
        check(!recomp_free_camera_photo_active(), "F1 refused outside fight modes");
        sample(0u, 0x80u); /* R3 */
        check(!recomp_free_camera_photo_active(), "R3 refused outside fight modes");
        sample(0u, 0u);
        keys[RECOMP_INPUT_HOST_KEY_P] = true;
        sample(0u, 0u);
        check(!frozen, "P freeze refused outside fight modes");
        keys[RECOMP_INPUT_HOST_KEY_P] = false;
        sample(0u, 0u);
        check(!frozen, "P freeze stays off outside fight modes");
    }

    /* Offline fight mode (state 5) allows free cam, and leaving for any menu turns it off. */
    mock_mode_state = 5u;
    check(recomp_free_camera_in_fight_mode() && recomp_free_camera_enter_photo(false, 0u) &&
        recomp_free_camera_photo_active(), "free cam works in offline fight modes");
    mock_mode_state = 4u; /* frontend menu */
    build();
    check(!recomp_free_camera_photo_active() && !frozen,
        "leaving a fight for a menu turns off an active free cam");
    /* A P-only freeze also thaws on leaving a fight for a menu. */
    mock_mode_state = 5u;
    keys[RECOMP_INPUT_HOST_KEY_P] = true;
    sample(0u, 0u);
    keys[RECOMP_INPUT_HOST_KEY_P] = false;
    check(frozen, "P freezes in offline fight mode");
    mock_mode_state = 4u;
    sample(0u, 0u);
    check(!frozen, "leaving a fight for a menu thaws a P freeze");
    mock_mode_state = 5u;
}

/* The game's five camera objects, at their guest addresses: the test's memory
   where the runtime keeps the guest's. */
static uint8_t camera_objects[RECOMP_FREE_CAMERA_OBJECT_COUNT * RECOMP_FREE_CAMERA_OBJECT_STRIDE];

static uint8_t *object_bytes(uint32_t address, size_t size)
{
    if (address == 0x008A56D0u && size == sizeof mock_mode_state) return &mock_mode_state;
    const size_t offset = address >= RECOMP_FREE_CAMERA_OBJECT_FIRST
        ? address - RECOMP_FREE_CAMERA_OBJECT_FIRST : sizeof camera_objects;
    if (offset + size > sizeof camera_objects) {
        fprintf(stderr, "free camera test failed: a guest access outside the camera objects\n");
        ++failures;
        return camera_objects;
    }
    return camera_objects + offset;
}

void recomp_guest_store(uint32_t destination, const void *source, size_t size)
{
    if (size == 0u) return;
    memcpy(object_bytes(destination, size), source, size);
}

void recomp_guest_load(void *destination, uint32_t source, size_t size)
{
    if (size == 0u) return;
    memcpy(destination, object_bytes(source, size), size);
}

static float object_float(uint32_t address)
{
    float value = 0.0f;
    recomp_guest_load(&value, address, sizeof value);
    return value;
}

int main(void)
{
    photo_tests();
    RecompFreeCamera camera;
    RecompFreeCameraControls controls;
    float target[3];

    const float eye[3] = {1.0f, 2.0f, 3.0f};
    const float ahead[3] = {1.0f, 2.0f, 13.0f};
    if (!recomp_free_camera_begin(&camera, eye, ahead, 0.8f)) {
        fprintf(stderr, "free camera test failed: begin from a level view\n");
        return 1;
    }
    check(near(camera.heading, 0.0f) && near(camera.pitch, 0.0f), "level view down +Z");
    check(near(camera.roll, 0.0f), "begin is level in roll");
    check(near(camera.focus, 10.0f) && near(camera.speed, 5.0f), "focus and speed from the gap");
    recomp_free_camera_target(&camera, target);
    check(near(target[0], 1.0f) && near(target[1], 2.0f) && near(target[2], 13.0f),
        "target reproduces the game's target");

    memset(&controls, 0, sizeof controls);
    controls.move[2] = 1.0f;
    recomp_free_camera_step(&camera, &controls, 1.0f);
    check(near(camera.position[2], 8.0f), "forward moves speed units a second");

    memset(&controls, 0, sizeof controls);
    controls.move[0] = 1.0f;
    controls.fast = true;
    recomp_free_camera_step(&camera, &controls, 0.5f);
    check(near(camera.position[0], -9.0f), "right strafes along -X at a zero heading, fast x4");

    memset(&controls, 0, sizeof controls);
    controls.look[0] = 1.0f;
    recomp_free_camera_step(&camera, &controls, 0.1f);
    check(camera.heading < 0.0f, "looking right turns the heading negative");
    recomp_free_camera_target(&camera, target);
    check(target[0] < camera.position[0], "looking right turns toward -X, the right-hand side");

    memset(&controls, 0, sizeof controls);
    float heading = camera.heading;
    controls.turn[0] = 0.25f;
    recomp_free_camera_step(&camera, &controls, 0.1f);
    check(near(camera.heading, heading - 0.25f), "a turn applies its radians at once");
    controls.turn[0] = NAN;
    recomp_free_camera_step(&camera, &controls, 0.1f);
    check(near(camera.heading, heading - 0.25f), "a non-finite turn is ignored");

    memset(&controls, 0, sizeof controls);
    controls.look[1] = 1.0f;
    for (int i = 0; i < 200; ++i) recomp_free_camera_step(&camera, &controls, 0.1f);
    check(camera.pitch < 1.5708f && camera.pitch > 1.5f, "pitch stops short of straight up");

    memset(&controls, 0, sizeof controls);
    controls.zoom = 1.0f;
    float before = camera.fov;
    recomp_free_camera_step(&camera, &controls, 0.5f);
    check(camera.fov < before, "zooming in narrows the field of view");

    memset(&controls, 0, sizeof controls);
    controls.roll = 1.0f;
    float level_heading = camera.heading;
    float level_pitch = camera.pitch;
    float level_x = camera.position[0];
    float level_y = camera.position[1];
    float level_z = camera.position[2];
    recomp_free_camera_step(&camera, &controls, 0.5f);
    check(near(camera.roll, 0.6f), "a full roll axis turns 1.2 radians a second");
    check(near(camera.position[0], level_x) && near(camera.position[1], level_y) &&
        near(camera.position[2], level_z) && near(camera.heading, level_heading) &&
        near(camera.pitch, level_pitch),
        "rolling moves nothing and leaves the view level");
    for (int i = 0; i < 200; ++i) recomp_free_camera_step(&camera, &controls, 0.1f);
    check(fabsf(camera.roll) <= 3.1416f, "a long roll wraps into half a turn");

    const float origin[3] = {0.0f, 0.0f, 0.0f};
    const float to_left[3] = {5.0f, 0.0f, 0.0f};
    check(recomp_free_camera_begin(&camera, origin, ahead, 0.8f), "begin at the origin");
    check(near(camera.roll, 0.0f), "begin clears a rolled camera");
    check(recomp_free_camera_look_at(&camera, to_left), "look at a point");
    recomp_free_camera_target(&camera, target);
    check(near(camera.position[0], 0.0f) && target[0] > 9.9f && fabsf(target[2]) < 1e-3f,
        "looking at a point keeps the position and faces it");
    check(!recomp_free_camera_look_at(&camera, origin), "looking at the camera's own position is refused");

    const float far_point[3] = {0.0f, 0.0f, 20.0f};
    check(recomp_free_camera_begin(&camera, origin, ahead, 0.2f), "begin for framing");
    check(recomp_free_camera_frame(&camera, far_point, 2.5f, 0.8f), "frame a far point");
    check(near(camera.position[2], 17.5f) && near(camera.fov, 0.8f) && near(camera.focus, 2.5f),
        "framing moves to the distance along the line of sight");

    RecompFreeCamera untouched = camera;
    check(!recomp_free_camera_begin(&camera, eye, eye, 0.8f), "eye on target is refused");
    check(memcmp(&untouched, &camera, sizeof camera) == 0, "a refused begin leaves the camera");
    const float nan_target[3] = {NAN, 0.0f, 0.0f};
    check(!recomp_free_camera_begin(&camera, eye, nan_target, 0.8f), "a non-finite target is refused");

    const float above[3] = {1.0f, 12.0f, 3.0f};
    check(recomp_free_camera_begin(&camera, eye, above, 0.8f), "begin looking straight up");
    check(camera.pitch < 1.5708f, "a vertical view is clamped below straight up");

    /* The game's camera objects. Flight starts level, and an object given back
       gets the rolls it held again, each in its own place. */
    const uint32_t first_object = RECOMP_FREE_CAMERA_OBJECT_FIRST + 2u * RECOMP_FREE_CAMERA_OBJECT_STRIDE;
    const uint32_t next_object = RECOMP_FREE_CAMERA_OBJECT_FIRST + RECOMP_FREE_CAMERA_OBJECT_STRIDE;
    RecompFreeCamera flown_camera;
    RecompFreeCameraGameRoll game_roll = {0.0f, 0.0f};
    recomp_free_camera_object_store(first_object, eye, ahead, 0.8f, 0.3f);
    const float build_roll = 0.1f;
    recomp_guest_store(first_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL, &build_roll, 4);
    check(recomp_free_camera_flight_begin(&flown_camera, first_object, &game_roll) &&
        near(flown_camera.roll, 0.0f) && near(game_roll.roll, 0.3f) && near(game_roll.build_roll, 0.1f),
        "flight starts level and saves both rolls the object held");

    recomp_free_camera_object_store(first_object, eye, ahead, 0.8f, 0.7f);
    check(near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_EYE), 1.0f) &&
        near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_EYE), 1.0f),
        "the store writes the eye to both places");
    check(near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_FOV), 0.8f) &&
        near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_FOV), 0.8f),
        "the store writes the field of view to both places");
    check(near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_ROLL), 0.7f) &&
        near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL), 0.7f),
        "the roll goes into both the object and the build copy");

    /* Flies the first object, then moves to the next built. */
    uint32_t flown = first_object;
    bool flying = true;
    recomp_free_camera_flight_leave(&flown, &flying, &game_roll, next_object);
    check(flown == next_object && !flying, "a switch takes the next object");
    check(near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_ROLL), 0.3f) &&
        near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL), 0.1f),
        "a switch restores each roll the object held");
    check(near(object_float(first_object + RECOMP_FREE_CAMERA_OBJECT_EYE), 1.0f),
        "leaving an object writes only the roll");

    recomp_free_camera_object_store(next_object, eye, ahead, 0.8f, -0.4f);
    check(near(object_float(next_object + RECOMP_FREE_CAMERA_OBJECT_ROLL), -0.4f) &&
        near(object_float(next_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL), -0.4f),
        "the roll keeps its sign in both places");

    /* Giving the camera back. */
    flown = next_object;
    flying = true;
    const RecompFreeCameraGameRoll given_back = {-0.2f, -0.25f};
    recomp_free_camera_flight_leave(&flown, &flying, &given_back, 0u);
    check(flown == 0u && !flying, "giving the camera back forgets the object");
    check(near(object_float(next_object + RECOMP_FREE_CAMERA_OBJECT_ROLL), -0.2f) &&
        near(object_float(next_object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL), -0.25f),
        "giving the camera back restores the rolls the object held");

    recomp_free_camera_object_store(next_object, eye, ahead, 0.8f, 0.5f);
    const RecompFreeCameraGameRoll unused = {0.0f, 0.0f};
    recomp_free_camera_flight_leave(&flown, &flying, &unused, next_object);
    check(near(object_float(next_object + RECOMP_FREE_CAMERA_OBJECT_ROLL), 0.5f),
        "an object the camera did not fly keeps its roll");

    /* The input the camera reads itself. */
    RecompFreeCameraKeys keys;
    float zoom = 0.0f, roll = 0.0f;
    memset(&keys, 0, sizeof keys);
    keys.active = true;
    keys.zoom_in = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(zoom, 1.0f) && near(roll, 0.0f), "Z narrows the field of view");
    keys.zoom_in = false;
    keys.zoom_out = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(zoom, -1.0f), "X widens it");
    keys.zoom_out = false;
    keys.dpad_up = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(zoom, 1.0f), "the d-pad's up zooms in");
    keys.dpad_up = false;
    keys.dpad_down = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(zoom, -1.0f), "the d-pad's down zooms out");
    keys.dpad_down = false;
    keys.roll_right = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(roll, 1.0f) && near(zoom, 0.0f), "] rolls one way");
    keys.roll_right = false;
    keys.roll_left = true;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(roll, -1.0f), "[ rolls the other way");

    /* Nothing while the camera is away: the pad is the game's then. */
    memset(&keys, 0, sizeof keys);
    keys.dpad_up = keys.zoom_in = keys.roll_right = true;
    zoom = roll = 9.0f;
    recomp_free_camera_keys(&keys, &zoom, &roll);
    check(near(zoom, 0.0f) && near(roll, 0.0f),
        "the d-pad and the field of view and roll keys do nothing while the camera is away");

    /* The left shoulder: a tap hides, a hold that rolled hides nothing, and a
       hold cut short by leaving the camera hides nothing either. */
    RecompFreeCameraShoulder shoulder;
    memset(&shoulder, 0, sizeof shoulder);
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f),
        "a shoulder press hides nothing yet");
    check(recomp_free_camera_shoulder(&shoulder, true, false, 0.0f),
        "a shoulder tap hides on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f),
        "the next hold starts level");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.6f),
        "rolling with the stick hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f),
        "centring the stick after a roll hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, true, false, 0.0f),
        "a shoulder that rolled hides nothing on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f),
        "a hold after a rolled one starts level");
    check(recomp_free_camera_shoulder(&shoulder, true, false, 0.0f),
        "the tap after a rolled hold hides again");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f),
        "a hold before leaving the camera");
    check(!recomp_free_camera_shoulder(&shoulder, false, false, 0.0f),
        "leaving the camera hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, false, true, 0.0f) &&
        !recomp_free_camera_shoulder(&shoulder, true, true, 0.0f) &&
        !recomp_free_camera_shoulder(&shoulder, true, false, 0.0f),
        "a hold begun before the camera took over hides nothing on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, 0.0f) &&
        recomp_free_camera_shoulder(&shoulder, true, false, 0.0f),
        "the next tap while flying hides again");

    if (failures == 0) printf("free camera test passed\n");
    return failures == 0 ? 0 : 1;
}
