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
uint32_t recomp_d3d8_swap_counter(void) { return frame; }
void recomp_fiber_set_switch_hook(RecompFiberSwitchHook hook) { (void)hook; }
static RecompInputCaptureHook capture_hook;
void recomp_input_host_set_capture_hook(RecompInputCaptureHook hook) { capture_hook = hook; }
static RecompInputGamepad key_buttons;
void recomp_input_host_keyboard_buttons(RecompInputGamepad *pressed) { *pressed = key_buttons; }
static uint32_t kb_port;
uint32_t recomp_input_host_keyboard_port(void) { return kb_port; }
static int b_key = 'X';
static const char *pad_src_names[] = {
    "A", "B", "X", "Y", "Back", "Start", "LB", "RB", "LT", "RT", "LS", "RS",
    "Up", "Down", "Left", "Right", "Misc", "P1", "P2", "P3", "P4", "Touchpad"
};
static const char *ps_src_names[] = {
    "Cross", "Circle", "Square", "Triangle", "Create", "Options", "L1", "R1", "L2", "R2", "L3", "R3",
    "Up", "Down", "Left", "Right", "Misc", "P1", "P2", "P3", "P4", "Touchpad"
};
static int default_pad_bind[RECOMP_INPUT_BIND_COUNT] = {
    12, 13, 14, 15, 5, 4, 0, 1, 2, 3, 6, 7, 8, 9
};
static bool port_ps[RECOMP_INPUT_PORT_COUNT];
static char port_ids[RECOMP_INPUT_PORT_COUNT][RECOMP_INPUT_PAD_ID_MAX] = {
    "045e:02ea", "045e:02ea", "054c:0ce6", ""
};
static char custom_pad_id[RECOMP_INPUT_PAD_ID_MAX];
static int custom_pad_bind[RECOMP_INPUT_BIND_COUNT];

int recomp_input_host_bound(unsigned binding, bool pad)
{
    if (!pad) return binding == RECOMP_INPUT_BIND_B ? b_key : -1;
    return binding < RECOMP_INPUT_BIND_COUNT ? default_pad_bind[binding] : -1;
}
const char *recomp_input_host_source_name(bool pad, int source)
{
    if (pad) return source >= 0 && source < (int)(sizeof pad_src_names / sizeof pad_src_names[0]) ? pad_src_names[source] : NULL;
    static char name[2];
    name[0] = (char)source;
    return source >= 'A' && source <= 'Z' ? name : NULL;
}
const char *recomp_input_host_source_label(bool pad, int source)
{
    if (!pad) return recomp_input_host_source_name(false, source);
    if (source < 0 || source >= (int)(sizeof pad_src_names / sizeof pad_src_names[0])) return NULL;
    return port_ps[0] ? ps_src_names[source] : pad_src_names[source];
}
const char *recomp_input_host_port_source_label(uint32_t port, int source)
{
    if (port >= RECOMP_INPUT_PORT_COUNT || source < 0 ||
        source >= (int)(sizeof pad_src_names / sizeof pad_src_names[0])) return NULL;
    return port_ps[port] ? ps_src_names[source] : pad_src_names[source];
}
bool recomp_input_host_pad_id(uint32_t port, char id[RECOMP_INPUT_PAD_ID_MAX])
{
    if (port >= RECOMP_INPUT_PORT_COUNT || port_ids[port][0] == '\0') { id[0] = '\0'; return false; }
    strcpy(id, port_ids[port]);
    return true;
}
int recomp_input_host_pad_bound(unsigned binding, const char *pad_id)
{
    if (binding >= RECOMP_INPUT_BIND_COUNT) return -1;
    if (pad_id != NULL && custom_pad_id[0] != '\0' && strcmp(pad_id, custom_pad_id) == 0)
        return custom_pad_bind[binding];
    return default_pad_bind[binding];
}
static bool keys[RECOMP_INPUT_HOST_KEY_COUNT];
bool recomp_input_host_key(RecompInputHostKey key) { return keys[key]; }
bool recomp_input_host_playstation_pad(void) { return port_ps[0]; }
bool recomp_input_host_port_playstation_pad(uint32_t port) { return port < RECOMP_INPUT_PORT_COUNT && port_ps[port]; }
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
static unsigned builds, blocks_calls, near_calls, cyl_calls;
void sub_000399D0(void) { ++builds; }
void sub_0014B4D0(void) { ++blocks_calls; recomp_runtime.registers.esp += 4u; recomp_runtime.registers.eax = 0u; }
void sub_0014B5E0(void) { ++near_calls; recomp_runtime.registers.esp += 4u; recomp_runtime.registers.eax = 1u; }
void sub_0014B690(void) { ++cyl_calls; recomp_runtime.registers.esp += 4u; }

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

static bool has_control(const RecompOverlayText *shown, const char *key, const char *label);
static bool has_control_pair(const RecompOverlayText *shown, const char *key, const char *key2, const char *label);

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
    check(has_control_pair(&shown, "Z", "X", "FOV") && has_control_pair(&shown, "K", "Esc", "Exit"),
        "the controls dock names a rebound B key and keeps both FOV keys");
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    sample(0u, 0u);
    build();
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    check(!recomp_free_camera_photo_active() && !frozen, "Escape leaves with B on K");
    sample(0u, 0u);
    b_key = 'X';
    check(recomp_free_camera_enter_photo(false, 0u), "enter for the B key");
    recomp_overlay_take(&shown);
    check(has_control_pair(&shown, "Z", "", "FOV") && has_control_pair(&shown, "X", "Esc", "Exit"),
        "the controls dock names X for Exit and drops X from FOV");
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
    check(shown.camera.input_style == RECOMP_OVERLAY_INPUT_XBOX && has_control(&shown, "L-Stick", "Move"),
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
    check(shown.camera.input_style == RECOMP_OVERLAY_INPUT_KEYBOARD && has_control(&shown, "WASD", "Move"),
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
}

/* The game's five camera objects, near plane global, and small scratch buffers
   for stack and stage cylinder occlusion tests. */
static uint8_t camera_objects[RECOMP_FREE_CAMERA_OBJECT_COUNT * RECOMP_FREE_CAMERA_OBJECT_STRIDE];
static float mock_near_plane = 0.3f;
static uint8_t mock_mode_state = 5u; /* match state by default */
static uint8_t mock_frontend_scene = 0xffu;
static uint32_t mock_frontend_table = 0u;
static uint8_t mock_attract_active = 0u;
static uint8_t mock_attract_scene = 0u;
static uint8_t mock_stack[64];
static uint8_t mock_cylinders[0x40];

static uint8_t *object_bytes(uint32_t address, size_t size)
{
    if (address == 0x00879C00u && size == sizeof mock_near_plane) {
        return (uint8_t *)(void *)&mock_near_plane;
    }
    if (address == 0x008A56D0u && size == sizeof mock_mode_state) return &mock_mode_state;
    if (address == 0x00DF5DD8u && size == sizeof mock_frontend_scene) return &mock_frontend_scene;
    if (address == 0x00DF5E08u && size == sizeof mock_frontend_table) return (uint8_t *)(void *)&mock_frontend_table;
    if (address == 0x0087F58Cu && size == sizeof mock_attract_active) return &mock_attract_active;
    if (address == 0x0087F590u && size == sizeof mock_attract_scene) return &mock_attract_scene;
    if (address >= 0x00001000u && address + size <= 0x00001000u + sizeof mock_stack) {
        return mock_stack + (address - 0x00001000u);
    }
    if (address >= 0x00002000u && address + size <= 0x00002000u + sizeof mock_cylinders) {
        return mock_cylinders + (address - 0x00002000u);
    }
    const size_t offset = address >= RECOMP_FREE_CAMERA_OBJECT_FIRST
        ? address - RECOMP_FREE_CAMERA_OBJECT_FIRST : sizeof camera_objects;
    if (offset + size > sizeof camera_objects) {
        fprintf(stderr, "free camera test failed: a guest access outside the camera objects (0x%08x)\n", address);
        ++failures;
        return camera_objects;
    }
    return camera_objects + offset;
}

static bool has_control(const RecompOverlayText *shown, const char *key, const char *label)
{
    for (unsigned i = 0u; i < shown->camera.control_count; ++i) {
        if (strcmp(shown->camera.controls[i].key, key) == 0 &&
            strcmp(shown->camera.controls[i].label, label) == 0) {
            return true;
        }
    }
    return false;
}

static bool has_control_pair(const RecompOverlayText *shown, const char *key, const char *key2, const char *label)
{
    for (unsigned i = 0u; i < shown->camera.control_count; ++i) {
        if (strcmp(shown->camera.controls[i].key, key) == 0 &&
            strcmp(shown->camera.controls[i].key2, key2) == 0 &&
            strcmp(shown->camera.controls[i].label, label) == 0) {
            return true;
        }
    }
    return false;
}

/* Regression and feature tests: LB hide UI in photo mode, per-controller
   button badges & custom rebindings, speed stepping, near plane & occlusion. */
static void hud_speed_clip_tests(void)
{
    RecompOverlayText shown;
    RecompInputGamepad pad;

    /* 1. LB tap hides and restores the photo mode UI while keeping the fight HUD hidden. */
    check(recomp_free_camera_enter_photo(true, 0u), "enter photo mode for LB hide test");
    recomp_overlay_take(&shown);
    check(shown.camera.active && hidden, "photo mode UI starts shown with fight HUD hidden");
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = 0xffu;
    capture_hook(0u, &pad, 0u);
    recomp_overlay_take(&shown);
    check(shown.camera.active, "holding LB does not hide UI yet");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    recomp_overlay_take(&shown);
    check(recomp_overlay_empty(&shown) && hidden,
        "releasing an LB tap hides the photo mode UI and keeps the fight HUD hidden");
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = 0xffu;
    capture_hook(0u, &pad, 0u);
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    recomp_overlay_take(&shown);
    check(shown.camera.active && hidden, "a second LB tap brings the photo mode UI back");

    /* Holding LB + right stick roll does NOT hide the UI on release. */
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = 0xffu;
    pad.thumb_rx = 24000;
    capture_hook(0u, &pad, 0u);
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    recomp_overlay_take(&shown);
    check(shown.camera.active, "LB + right stick roll does not hide UI on release");

    /* H key toggles photo mode UI visibility too. */
    keys[RECOMP_INPUT_HOST_KEY_H] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_H] = false;
    recomp_overlay_take(&shown);
    check(recomp_overlay_empty(&shown) && hidden, "H hides the photo mode UI");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_H] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_H] = false;
    recomp_overlay_take(&shown);
    check(shown.camera.active, "H again shows the photo mode UI");

    /* 2. Speed stepping: L3 cycles, LB + D-pad Up/Down steps without hiding UI, -/+ steps on keyboard. */
    check(near(shown.camera.speed_multiplier, 1.0f), "speed starts at 1x");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0x0040u); /* L3 press -> 2x */
    recomp_overlay_take(&shown);
    check(near(shown.camera.speed_multiplier, 2.0f), "L3 steps speed from 1x to 2x");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    /* LB + D-pad Up -> 4x, and releasing LB keeps UI shown. */
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[RECOMP_INPUT_ANALOG_WHITE] = 0xffu;
    pad.buttons = 0x0001u; /* D-pad Up */
    capture_hook(0u, &pad, 0u);
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    recomp_overlay_take(&shown);
    check(near(shown.camera.speed_multiplier, 4.0f) && shown.camera.active,
        "LB + D-pad Up steps speed to 4x without hiding UI on release");
    /* Keyboard + steps up to 8x, 16x, clamps at 16x; - steps back down. */
    for (int step = 0; step < 3; ++step) {
        keys[RECOMP_INPUT_HOST_KEY_EQUALS] = true;
        memset(&pad, 0, sizeof pad);
        capture_hook(0u, &pad, 0u);
        keys[RECOMP_INPUT_HOST_KEY_EQUALS] = false;
        memset(&pad, 0, sizeof pad);
        capture_hook(0u, &pad, 0u);
    }
    recomp_overlay_take(&shown);
    check(near(shown.camera.speed_multiplier, 16.0f), "+ steps speed up and clamps at 16x");
    keys[RECOMP_INPUT_HOST_KEY_MINUS] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_MINUS] = false;
    recomp_overlay_take(&shown);
    check(near(shown.camera.speed_multiplier, 8.0f), "- steps speed down from 16x to 8x");

    /* Leave and verify speed resets on next entry. */
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    recomp_runtime.registers.esi = 0u;
    build();
    check(!recomp_free_camera_photo_active(), "leave after speed test");

    /* 3. Per-controller button prompts & per-model custom rebindings. */
    port_ps[0] = false;
    port_ps[2] = true;
    memcpy(custom_pad_bind, default_pad_bind, sizeof custom_pad_bind);
    strcpy(custom_pad_id, "054c:0ce6");
    custom_pad_bind[RECOMP_INPUT_BIND_WHITE] = 17; /* P1 */
    custom_pad_bind[RECOMP_INPUT_BIND_A] = 18;     /* P2 */

    /* Port 0 (Xbox): standard Xbox badges. */
    check(recomp_free_camera_enter_photo(true, 0u), "enter on port 0 Xbox");
    memset(&pad, 0, sizeof pad);
    pad.analog_buttons[RECOMP_INPUT_ANALOG_A] = 0xffu;
    capture_hook(0u, &pad, 0u);
    recomp_free_camera_enter_photo(true, 0u);
    recomp_overlay_take(&shown);
    check(shown.camera.input_style == RECOMP_OVERLAY_INPUT_XBOX &&
        has_control(&shown, "A", "Boost") && has_control(&shown, "LB", "Hide UI") &&
        has_control(&shown, "LS", "Speed") && has_control(&shown, "B", "Exit"),
        "port 0 Xbox shows Xbox per-controller badges");

    /* Leave port 0, enter on port 2 (PlayStation with per-model custom bindings). */
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    check(recomp_free_camera_enter_photo(true, 2u), "enter on port 2 DualSense from pause menu");
    recomp_overlay_take(&shown);
    check(shown.camera.input_style == RECOMP_OVERLAY_INPUT_PLAYSTATION &&
        has_control(&shown, "P2", "Boost") && has_control(&shown, "P1", "Hide UI") &&
        has_control(&shown, "L3", "Speed") && has_control(&shown, "Circle", "Exit") &&
        has_control(&shown, "Options", "Freeze"),
        "port 2 PlayStation shows PlayStation style and its per-controller rebound buttons");

    /* 4. Close-up geometry fix: near plane lowers to 0.03 while active, stays after
       camera_setup re-apply, and stage occlusion hooks suppress wall/pillar fade. */
    const float init_eye[3] = {0.0f, 1.5f, 17.0f};
    const float init_target[3] = {0.0f, 1.0f, 0.0f};
    recomp_free_camera_object_store(RECOMP_FREE_CAMERA_OBJECT_FIRST, init_eye, init_target, 0.35f, 0.0f);
    mock_near_plane = 0.3f;
    recomp_runtime.registers.esi = RECOMP_FREE_CAMERA_OBJECT_FIRST;
    build();
    check(near(mock_near_plane, 0.03f), "camera build lowers near clip plane to 0.03 while flying");
    mock_near_plane = 0.3f; /* simulate camera_setup_view_cone resetting it */
    recomp_free_camera_apply_near_plane();
    check(near(mock_near_plane, 0.03f), "recomp_free_camera_apply_near_plane keeps 0.03 while flying");

    /* Stage occlusion hooks suppress fade while active. */
    RecompFunction fn_blocks = recomp_free_camera_lookup_manual(0x0014B4D0u);
    RecompFunction fn_near = recomp_free_camera_lookup_manual(0x0014B5E0u);
    RecompFunction fn_cyl = recomp_free_camera_lookup_manual(0x0014B690u);
    check(fn_blocks != NULL && fn_near != NULL && fn_cyl != NULL, "stage occlusion hooks resolve");
    recomp_runtime.registers.esp = 0x00001000u;
    fn_blocks();
    check(recomp_runtime.registers.eax == 1u && recomp_runtime.registers.esp == 0x00001004u,
        "stage_mesh_blocks_segment reports clear while flying");
    recomp_runtime.registers.esp = 0x00001000u;
    fn_near();
    check(recomp_runtime.registers.eax == 0u && recomp_runtime.registers.esp == 0x00001004u,
        "stage_mesh_near_point reports clear while flying");
    float faded = 0.25f;
    uint32_t occ = 1u;
    recomp_guest_store(0x00002018u, &faded, sizeof faded);
    recomp_guest_store(0x0000201cu, &occ, sizeof occ);
    uint32_t cyl_ptr = 0x00002000u;
    int32_t cyl_cnt = 1;
    recomp_guest_store(0x00001004u, &cyl_ptr, sizeof cyl_ptr);
    recomp_guest_store(0x00001008u, &cyl_cnt, sizeof cyl_cnt);
    recomp_runtime.registers.esp = 0x00001000u;
    fn_cyl();
    recomp_guest_load(&faded, 0x00002018u, sizeof faded);
    recomp_guest_load(&occ, 0x0000201cu, sizeof occ);
    check(near(faded, 1.0f) && occ == 0u && recomp_runtime.registers.esp == 0x00001004u,
        "stage_cylinder_occlusion keeps pillars opaque while flying");

    /* Leave photo mode: near plane restores to 0.3 and occlusion hooks delegate to lifted code. */
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(2u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_ESCAPE] = false;
    build();
    check(!recomp_free_camera_photo_active() && near(mock_near_plane, 0.3f),
        "leaving restores game near clip plane to 0.3");
    const unsigned b0 = blocks_calls, n0 = near_calls, c0 = cyl_calls;
    recomp_runtime.registers.esp = 0x00001000u; fn_blocks();
    recomp_runtime.registers.esp = 0x00001000u; fn_near();
    recomp_runtime.registers.esp = 0x00001000u; fn_cyl();
    check(blocks_calls == b0 + 1u && near_calls == n0 + 1u && cyl_calls == c0 + 1u,
        "stage occlusion hooks pass through to lifted game code when camera is off");

    custom_pad_id[0] = '\0';
    port_ps[2] = false;
    recomp_runtime.registers.esi = 0u;

    /* 5. Title screen & main/title menu disable free camera. */
    mock_mode_state = 4u;
    mock_frontend_scene = 0u;
    mock_frontend_table = 0x00442190u;
    check(!recomp_free_camera_enter_photo(false, 0u), "enter_photo refused on title/main menu");
    keys[RECOMP_INPUT_HOST_KEY_F1] = true;
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);
    keys[RECOMP_INPUT_HOST_KEY_F1] = false;
    check(!recomp_free_camera_photo_active(), "F1 refused on title/main menu");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0x0080u); /* R3 */
    check(!recomp_free_camera_photo_active(), "R3 refused on title/main menu");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);

    /* Press Start title screen (state 1, attract scene 2) also disables free cam. */
    mock_mode_state = 1u;
    mock_attract_active = 1u;
    mock_attract_scene = 2u;
    check(!recomp_free_camera_enter_photo(false, 0u), "enter_photo refused on Press Start title screen");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0x0080u);
    check(!recomp_free_camera_photo_active(), "R3 refused on Press Start title screen");
    memset(&pad, 0, sizeof pad);
    capture_hook(0u, &pad, 0u);

    /* Attract demo fight (state 1, attract scene 4) still allows free cam. */
    mock_attract_scene = 4u;
    check(recomp_free_camera_enter_photo(false, 0u) && recomp_free_camera_photo_active(),
        "free cam still works in attract demo fights");
    /* Transitioning onto the title/main menu releases an active free cam. */
    mock_mode_state = 4u;
    mock_frontend_scene = 0u;
    mock_frontend_table = 0x00442190u;
    build();
    check(!recomp_free_camera_photo_active() && !frozen,
        "returning to the title/main menu turns off an active free cam");
    mock_mode_state = 5u;
    mock_attract_active = 0u;
    mock_attract_scene = 0u;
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
    hud_speed_clip_tests();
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

    /* The left shoulder: a tap hides, a hold that ran a chord hides nothing, and
       a hold cut short by leaving the camera hides nothing either. */
    RecompFreeCameraShoulder shoulder;
    memset(&shoulder, 0, sizeof shoulder);
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false),
        "a shoulder press hides nothing yet");
    check(recomp_free_camera_shoulder(&shoulder, true, false, false),
        "a shoulder tap hides on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false),
        "the next hold starts level");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, true),
        "rolling or stepping with the shoulder hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false),
        "centring after a chord hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, true, false, false),
        "a shoulder that ran a chord hides nothing on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false),
        "a hold after a chord starts level");
    check(recomp_free_camera_shoulder(&shoulder, true, false, false),
        "the tap after a chord hides again");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false),
        "a hold before leaving the camera");
    check(!recomp_free_camera_shoulder(&shoulder, false, false, false),
        "leaving the camera hides nothing");
    check(!recomp_free_camera_shoulder(&shoulder, false, true, false) &&
        !recomp_free_camera_shoulder(&shoulder, true, true, false) &&
        !recomp_free_camera_shoulder(&shoulder, true, false, false),
        "a hold begun before the camera took over hides nothing on release");
    check(!recomp_free_camera_shoulder(&shoulder, true, true, false) &&
        recomp_free_camera_shoulder(&shoulder, true, false, false),
        "the next tap while flying hides again");

    /* Pure speed-gear state machine: wrapping cycle, clamped up/down, stale-hold guard. */
    RecompFreeCameraSpeed speed;
    recomp_free_camera_speed_reset(&speed);
    check(near(recomp_free_camera_speed_multiplier(&speed), 1.0f), "speed starts at 1x");
    check(!recomp_free_camera_speed_step(&speed, false, true, false, false) &&
        !recomp_free_camera_speed_step(&speed, true, true, false, false),
        "a cycle hold begun before flight does not fire on entry");
    check(!recomp_free_camera_speed_step(&speed, true, false, false, false) &&
        recomp_free_camera_speed_step(&speed, true, true, false, false) &&
        near(recomp_free_camera_speed_multiplier(&speed), 2.0f),
        "fresh cycle press steps 1x -> 2x");
    for (int i = 0; i < 4; ++i) {
        recomp_free_camera_speed_step(&speed, true, false, false, false);
        recomp_free_camera_speed_step(&speed, true, true, false, false);
    }
    check(near(recomp_free_camera_speed_multiplier(&speed), 0.25f), "cycling past 16x wraps to 0.25x");
    check(!recomp_free_camera_speed_step(&speed, true, false, false, true), "down clamps at 0.25x");
    check(recomp_free_camera_speed_step(&speed, true, false, true, false) &&
        near(recomp_free_camera_speed_multiplier(&speed), 0.5f), "up steps 0.25x -> 0.5x");

    if (failures == 0) printf("free camera test passed\n");
    return failures == 0 ? 0 : 1;
}
