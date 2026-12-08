/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_adapter.h"
#include "d3d8_adapter.h"
#include "fiber_adapter.h"
#include "free_camera.h"
#include "free_camera_input.h"
#include "free_camera_object.h"
#include "input_host_win32.h"
#include "input_pulse_source.h"
#include "overlay_text.h"
#include "scene_freeze_adapter.h"
#include "screenshot.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Free camera: RECOMP_FREE_CAMERA=1 lets F1, ` (backquote) or clicking the
   right stick take the game's camera and fly it. The flying itself is
   free_camera.c, shared with the DOA3 and DOAXBV ports; this file is DOA2U's
   side of it, with their controls.

   DOA2U keeps five camera objects of 0xCE0 bytes from 0x00805F70; their
   layout and the free camera's writes to them are free_camera_object.c. The
   game's camera logic sets the eye, target and vertical field of view, and
   keeps a working copy that the camera task (0x0003E490) builds with
   0x000399D0 into the frame's view and projection matrices (+0x150, +0x190),
   rolled by its +0xDC. The same layout and build as DOA3's, compiled with SSE.

   Every direct call in the lifted program asks recomp_lookup_manual first, so
   this file wraps that build without changing the generated program: the
   wrapper puts the free camera's eye, target, field of view and roll in both
   places for that build and leaves them there, so the game also culls for the
   free camera. An object the camera leaves, by giving it back or by moving to
   the next one, gets back the roll it had when the camera took it up; the
   game's camera logic then takes it over again.

   The free camera flies the first object built after it is taken up, again
   whenever the one it flies stops being built, and C or the X button moves
   it to the next object the game built in the last frame.

   While it flies, the pad and keyboard are its own and the game sees a still
   pad: left stick or WASD move, right stick, the arrow keys or a right-mouse
   drag look, the triggers or Q / E go down / up, A or Shift is fast, B or
   Ctrl slow, Z / X or the d-pad's up / down zoom, and [ / ] or the left
   shoulder with the right stick roll. Y or R returns to the view it started
   from, and the d-pad's left or \ turns it to the next fighter. The arrow
   keys press the d-pad for the game, so the camera leaves those buttons out
   while the keys are down. F12, or the d-pad's right while flying, saves a
   screenshot of the game's frame (screenshot.c). Back is never a control,
   as in the DOA3 port.

   P, or START while flying, freezes the scene (scene_freeze_adapter.c);
   H or the left shoulder hides the game's 2D overlay and this panel, the
   shoulder when let go if it did not roll, and . or the right shoulder moves
   a frozen scene on one frame (held, it keeps stepping). Putting the camera
   away thaws the scene. The game polls the controller from a task the freeze
   skips, so while frozen the freeze calls back once a frame and the controls
   are sampled here. */
enum {
    CAMERA_BUILD = 0x000399D0u,
    CAMERA_FIRST = RECOMP_FREE_CAMERA_OBJECT_FIRST,
    CAMERA_STRIDE = RECOMP_FREE_CAMERA_OBJECT_STRIDE,
    CAMERA_COUNT = RECOMP_FREE_CAMERA_OBJECT_COUNT,
    XBOX_DPAD_UP = 0x0001u,
    XBOX_DPAD_DOWN = 0x0002u,
    XBOX_DPAD_LEFT = 0x0004u,
    XBOX_DPAD_RIGHT = 0x0008u,
    XBOX_START = 0x0010u,
    XBOX_BACK = 0x0020u,
    XBOX_LEFT_THUMB = 0x0040u,
    XBOX_RIGHT_THUMB = 0x0080u,
    ANALOG_PRESSED = 0x20u,
    STEP_REPEAT_AFTER_MS = 500u,
    /* Each fighter's bones: 32 matrices of 64 bytes from 0x00875C20, 0x800
       bytes apart, hips first. Slots 2 and 3 are tag partners. */
    FIGHTER_BONES = 0x00875C20u,
    FIGHTER_BONES_STRIDE = 0x800u,
    FIGHTERS = 4u,
    /* The task that updates and builds the cameras; it draws nothing. */
    CAMERA_TASK_FUNCTION = 0x0003E490u,
    /* Stage camera-occlusion fade tests (cdecl): walls/pillars fade to zero
       when close to the camera or between the camera and a fighter. */
    STAGE_MESH_BLOCKS_SEGMENT = 0x0014B4D0u,
    STAGE_MESH_NEAR_POINT = 0x0014B5E0u,
    STAGE_CYLINDER_OCCLUSION = 0x0014B690u,
};

/* The lifted bodies of the camera build and stage occlusion fade helpers. */
extern void sub_000399D0(void);
extern void sub_0014B4D0(void);
extern void sub_0014B5E0(void);
extern void sub_0014B690(void);

static const float STICK_DEADZONE = 0.15f;
/* At a field of view of one radian. */
static const float MOUSE_RADIANS_PER_PIXEL = 0.004f;
/* DOA2U's cameras stand far back with a narrow field of view (about 17 units
   from the target at 19 degrees in a fight, a fighter being under 2 units
   tall), so the camera flies at half the shared model's speed (free_camera.c:
   half the eye-to-target distance per second). */
static const float SPEED_SCALE = 0.5f;
/* The camera steps once per build of the object it flies, once a frame, by
   the time since its last step; after a stall longer than MAX_STEP_SECONDS
   it steps one 60 Hz frame instead, so it does not jump. */
static const float FRAME_SECONDS = 1.0f / 60.0f;
static const double MAX_STEP_SECONDS = 0.1;

static struct {
    int enabled;              /* -1 until RECOMP_FREE_CAMERA is read */
    bool installed;           /* recomp_free_camera_install ran this boot */
    bool online;              /* this run has Live or a synctest */
    bool active, started;
    bool ui_hidden;           /* hides the free camera / photo mode overlay UI */
    bool toggle_held, freeze_held, overlay_held, cycle_held, reset_held, aim_held, step_held, shot_held;
    RecompFreeCameraShoulder shoulder;
    RecompFreeCameraSpeed speed;
    bool r3_held;             /* the right stick's click, last sample */
    /* Photo mode: the camera taken, the scene frozen, the HUD hidden, and a
       help strip the saved shot leaves out. Back or Escape leaves it. */
    bool photo, photo_from_pause, photo_leave;
    /* B left photo mode and is still down: the game must not see it pressed,
       or the pause menu that comes back would take it as Back. */
    bool photo_b_held;
    /* The same for the keyboard's B key while another pad drives. */
    bool key_b_held;
    /* The pad that drives the camera: the pausing player's in photo mode from
       the pause menu, else 0. It stays until a B that left is let go. */
    uint32_t port;
    uint64_t step_since;
    uint32_t object;          /* the camera object flown, 0 for the next built */
    RecompFreeCameraGameRoll game_roll; /* the flown object's rolls when taken up */
    RecompFreeCameraNearPlane near_plane;
    double stepped_seconds;   /* when the camera last stepped */
    RecompFreeCamera camera, home;
    RecompFreeCameraControls controls;
    float base_speed;         /* 1.0x world units/sec for the current camera */
    /* Objects built in this frame and the last (bit per object). */
    uint32_t built_frame, built_now, built_last;
    /* The presented frame of the last camera build of any object; 2D screens
       such as the Gallery never build one. */
    uint32_t last_build_frame;
    bool build_seen;
    bool cycle_pending, reset_pending;
    int aim_fighter;          /* next fighter to turn to; -1 none pending */
    unsigned aim_next;
    /* The hint lists pad buttons once a pad was last used, keys once a key was. */
    int controller_hints;
    /* Test hooks: RECOMP_FREE_CAMERA_AT=<build> takes the camera up at that
       build of any object; RECOMP_FREE_CAMERA_DRIFT=right,up,forward,turn,pitch
       holds those controls (each -1 to 1) from then on;
       RECOMP_FREE_CAMERA_FREEZE_AT=<frame> freezes the scene at that
       presented frame; RECOMP_FREE_CAMERA_PHOTO_EXIT_AT=<frame> leaves photo
       mode at it, as Back does. */
    unsigned long take_at, freeze_at, photo_exit_at, builds;
    bool drifting;
    RecompFreeCameraControls drift;
} state = {
    .enabled = -1,
    .aim_fighter = -1,
    .controller_hints = -1,
    .speed = {.step = RECOMP_FREE_CAMERA_SPEED_DEFAULT},
};

static bool enabled(void)
{
    if (state.enabled < 0) {
        const char *text = getenv("RECOMP_FREE_CAMERA");
        state.enabled = text != NULL && *text == '1';
        const char *at = getenv("RECOMP_FREE_CAMERA_AT");
        state.take_at = at ? strtoul(at, NULL, 10) : 0;
        const char *freeze = getenv("RECOMP_FREE_CAMERA_FREEZE_AT");
        state.freeze_at = freeze ? strtoul(freeze, NULL, 10) : 0;
        const char *photo_exit = getenv("RECOMP_FREE_CAMERA_PHOTO_EXIT_AT");
        state.photo_exit_at = photo_exit ? strtoul(photo_exit, NULL, 10) : 0;
        const char *drift = getenv("RECOMP_FREE_CAMERA_DRIFT");
        if (drift) {
            float v[5] = {0};
            sscanf(drift, "%f,%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3], &v[4]);
            state.drift.move[0] = v[0]; state.drift.move[1] = v[1]; state.drift.move[2] = v[2];
            state.drift.look[0] = v[3]; state.drift.look[1] = v[4];
            state.drifting = true;
        }
    }
    return state.enabled != 0;
}

/* The pause menu takes the menu back once photo mode leaves; the runner wires
   this to fight_menu.c. It runs from the camera build, inside the camera task,
   which is a safe place to call the game's pause menu. */
static void (*photo_exit_hook)(void);

static void clear_photo(void)
{
    state.photo = false;
    state.photo_from_pause = false;
    state.photo_leave = false;
}

/* A camera build within this many presented frames means a 3D scene is running. */
#define BUILD_STALE_FRAMES 8u

static bool camera_building(uint32_t frame)
{
    return state.build_seen && frame - state.last_build_frame <= BUILD_STALE_FRAMES;
}

static void capture(uint32_t port, RecompInputGamepad *g, uint16_t stick_clicks);
static void frozen_frame(uint32_t frame);
static void hint_panel(void);
static void set_active(bool active);

static void set_hooks(bool on)
{
    recomp_input_host_set_capture_hook(on ? capture : NULL);
    recomp_fiber_set_switch_hook(on ? recomp_scene_freeze_switch : NULL);
    recomp_scene_freeze_set_frame_hook(on ? frozen_frame : NULL);
}

bool recomp_free_camera_install(bool online)
{
    /* The camera and the freeze change one game's memory or timing only, so
       a Live fight or a synctest would desync. */
    state.online = online;
    state.installed = true;
    if (!enabled()) return false;
    if (online) {
        set_active(false);
        fprintf(stderr, "recomp free camera: off for this session\n");
    }
    set_hooks(!online);
    return !online;
}

void recomp_free_camera_set_enabled(bool on)
{
    if (enabled() == on) return;
    state.enabled = on ? 1 : 0;
    if (state.online) return;
    if (!on) {
        if (recomp_scene_freeze_active()) recomp_scene_freeze_set(false);
        /* A paused scene hidden with H has no camera to unhide it once the keys are gone. */
        recomp_scene_freeze_set_overlay_hidden(false);
        if (state.active) set_active(false);
    }
    set_hooks(on);
}

void recomp_free_camera_set_online(bool online)
{
    if (state.online == online) return;
    state.online = online;
    if (!state.installed) return;
    if (online) {
        if (recomp_scene_freeze_active()) recomp_scene_freeze_set(false);
        /* A paused scene hidden with H has no camera to unhide it once the keys are gone. */
        recomp_scene_freeze_set_overlay_hidden(false);
        if (state.active) set_active(false);
        set_hooks(false);
        fprintf(stderr, "recomp free camera: off while logged on to DOA ONLINE\n");
    } else {
        set_hooks(enabled());
    }
}

bool recomp_free_camera_enabled(void) { return enabled() && !state.online; }
bool recomp_free_camera_available(void) { return enabled() && !state.online && state.installed; }
bool recomp_free_camera_active(void) { return state.active; }
bool recomp_free_camera_photo_active(void) { return state.photo; }

static bool flying_hooks_active(void)
{
    return state.active && !state.online && enabled();
}

static void apply_speed(void)
{
    if (state.started) state.camera.speed = state.base_speed * recomp_free_camera_speed_multiplier(&state.speed);
}

void recomp_free_camera_apply_near_plane(void)
{
    if (flying_hooks_active()) recomp_free_camera_near_plane_apply(&state.near_plane);
}

static void toggle_ui_hidden(void)
{
    if (!state.active) {
        recomp_scene_freeze_set_overlay_hidden(!recomp_scene_freeze_overlay_hidden());
        return;
    }
    state.ui_hidden = !state.ui_hidden;
    /* Photo mode keeps the fight HUD hidden; non-photo free cam hides both together. */
    if (!state.photo) recomp_scene_freeze_set_overlay_hidden(state.ui_hidden);
    hint_panel();
}

static const char *pad_binding_label(uint32_t port, bool has_pad, const char *pad_id,
    RecompInputBinding binding, const char *fallback)
{
    const int source = has_pad
        ? recomp_input_host_pad_bound(binding, pad_id)
        : recomp_input_host_bound(binding, true);
    const char *label = has_pad
        ? recomp_input_host_port_source_label(port, source)
        : recomp_input_host_source_label(true, source);
    return label != NULL ? label : fallback;
}

bool recomp_free_camera_enter_photo(bool from_pause, uint32_t port)
{
    if (!recomp_free_camera_available() || !recomp_free_camera_in_fight_mode()) return false;
    state.port = port < RECOMP_INPUT_PORT_COUNT ? port : 0u;
    state.photo = true;
    state.photo_from_pause = from_pause;
    state.photo_leave = false;
    state.ui_hidden = false;
    if (from_pause && state.port != recomp_input_host_keyboard_port() &&
        recomp_input_host_pad_connected(state.port)) {
        state.controller_hints = 1;
    }
    if (!state.active) set_active(true);
    /* Entry freezes the scene and hides the fight's HUD, panel and bars. The
       camera HUD is the runtime's, so the saved shot leaves it out. */
    recomp_scene_freeze_set(true);
    recomp_scene_freeze_set_overlay_hidden(true);
    hint_panel();
    fprintf(stderr, "recomp free camera: photo mode on%s\n", from_pause ? " from the pause menu" : "");
    return true;
}

void recomp_free_camera_set_photo_exit(void (*hook)(void))
{
    photo_exit_hook = hook;
}

/* Called from the camera build, or from the frozen frame when no camera is
   being built: gives the camera back and, from the pause menu's entry, puts
   the pause menu up again. */
static void leave_photo(void)
{
    const bool from_pause = state.photo_from_pause;
    state.photo = false;
    state.photo_leave = false;
    state.photo_from_pause = false;
    if (state.active) set_active(false);
    fprintf(stderr, "recomp free camera: photo mode off\n");
    if (from_pause && photo_exit_hook != NULL) photo_exit_hook();
}

static float stick(int16_t value)
{
    float v = value / 32767.0f;
    if (fabsf(v) < STICK_DEADZONE) return 0.0f;
    return v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
}

static bool pressed(const RecompInputGamepad *g, unsigned analog)
{
    return g->analog_buttons[analog] >= ANALOG_PRESSED;
}

static double seconds_now(void)
{
    struct timespec now;
    return timespec_get(&now, TIME_UTC) == 0 ? 0.0 : (double)now.tv_sec + now.tv_nsec / 1e9;
}

static void set_active(bool active)
{
    state.active = active;
    /* An object the camera leaves is given back its roll, whatever the reason:
       giving the camera back or DOA ONLINE taking it away. */
    recomp_free_camera_flight_leave(&state.object, &state.started, &state.game_roll, 0u);
    state.aim_fighter = -1;
    /* A frozen scene keeps building the camera while it flies. */
    recomp_scene_freeze_keep(active ? CAMERA_TASK_FUNCTION : 0u);
    if (!active) {
        clear_photo();
        recomp_free_camera_near_plane_restore(&state.near_plane);
        state.ui_hidden = false;
        recomp_free_camera_speed_reset(&state.speed);
        recomp_scene_freeze_set(false);
        recomp_scene_freeze_set_overlay_hidden(false);
        RecompOverlayText empty;
        recomp_overlay_clear(&empty);
        recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &empty);
    } else {
        state.ui_hidden = false;
        hint_panel();
    }
    fprintf(stderr, "recomp free camera: %s\n", active ? "on" : "off");
}

static void populate_controller_controls(RecompOverlayText *text)
{
    char pad_id[RECOMP_INPUT_PAD_ID_MAX];
    const bool has_pad = recomp_input_host_pad_id(state.port, pad_id);
    const bool is_ps = has_pad
        ? recomp_input_host_port_playstation_pad(state.port)
        : recomp_input_host_playstation_pad();
    text->camera.input_style = is_ps ? RECOMP_OVERLAY_INPUT_PLAYSTATION : RECOMP_OVERLAY_INPUT_XBOX;

#define PAD(bind, ps_fb, xb_fb) pad_binding_label(state.port, has_pad, pad_id, RECOMP_INPUT_BIND_##bind, is_ps ? (ps_fb) : (xb_fb))
    const char *a = PAD(A, "Cross", "A");
    const char *b = PAD(B, "Circle", "B");
    const char *x = PAD(X, "Square", "X");
    const char *y = PAD(Y, "Triangle", "Y");
    const char *lb = PAD(WHITE, "L1", "LB");
    const char *rb = PAD(BLACK, "R1", "RB");
    const char *lt = PAD(LTRIG, "L2", "LT");
    const char *rt = PAD(RTRIG, "R2", "RT");
    const char *start = PAD(START, "Options", "Start");
    const char *d_up = PAD(UP, "Up", "Up");
    const char *d_dn = PAD(DOWN, "Down", "Down");
    const char *d_left = PAD(LEFT, "Left", "Left");
    const char *d_right = PAD(RIGHT, "Right", "Right");
#undef PAD
    const bool std_ud = strcmp(d_up, "Up") == 0 && strcmp(d_dn, "Down") == 0;
    const char *d_l_chip = strcmp(d_left, "Left") == 0 ? "D-Left" : d_left;
    const char *d_r_chip = strcmp(d_right, "Right") == 0 ? "D-Right" : d_right;

    recomp_overlay_add_control(text, 0u, "L-Stick", '\0', NULL, "Move");
    recomp_overlay_add_control(text, 0u, "R-Stick", '\0', NULL, "Look");
    recomp_overlay_add_control(text, 0u, lt, '/', rt, "Down/Up");
    recomp_overlay_add_control(text, 0u, std_ud ? "D-Up" : d_up, '/', std_ud ? "Dn" : d_dn, "FOV");
    recomp_overlay_add_control(text, 0u, lb, '+', "R-Stick", "Roll");
    recomp_overlay_add_control(text, 0u, is_ps ? "L3" : "LS", '\0', NULL, "Speed");
    recomp_overlay_add_control(text, 0u, a, '\0', NULL, "Boost");

    recomp_overlay_add_control(text, 1u, x, '\0', NULL, "Camera");
    recomp_overlay_add_control(text, 1u, y, '\0', NULL, "Reset");
    recomp_overlay_add_control(text, 1u, d_l_chip, '\0', NULL, "Fighter");
    recomp_overlay_add_control(text, 1u, start, '\0', NULL, "Freeze");
    recomp_overlay_add_control(text, 1u, rb, '\0', NULL, "Step");
    recomp_overlay_add_control(text, 1u, lb, '\0', NULL, "Hide UI");
    recomp_overlay_add_control(text, 1u, d_r_chip, '\0', NULL, "Shot");
    recomp_overlay_add_control(text, 1u, state.photo ? b : (is_ps ? "R3" : "RS"), '\0', NULL,
        state.photo ? "Exit" : "Off");
}

static void populate_keyboard_controls(RecompOverlayText *text)
{
    text->camera.input_style = RECOMP_OVERLAY_INPUT_KEYBOARD;
    const int b_key = state.photo ? recomp_input_host_bound(RECOMP_INPUT_BIND_B, false) : -1;
    const char *b_name = !state.photo || b_key == 0x1b ? NULL : recomp_input_host_source_name(false, b_key);

    recomp_overlay_add_control(text, 0u, "WASD", '\0', NULL, "Move");
    recomp_overlay_add_control(text, 0u, "Q", '/', "E", "Down/Up");
    recomp_overlay_add_control(text, 0u, "Arrows", '/', "RMB", "Look");
    if (state.photo && b_key == 'X') recomp_overlay_add_control(text, 0u, "Z", '\0', NULL, "FOV");
    else if (state.photo && b_key == 'Z') recomp_overlay_add_control(text, 0u, "X", '\0', NULL, "FOV");
    else recomp_overlay_add_control(text, 0u, "Z", '/', "X", "FOV");
    recomp_overlay_add_control(text, 0u, "[", '/', "]", "Roll");
    recomp_overlay_add_control(text, 0u, "-", '/', "+", "Speed");
    recomp_overlay_add_control(text, 0u, "Shift", '/', "Ctrl", "Boost/Slow");

    recomp_overlay_add_control(text, 1u, "C", '\0', NULL, "Camera");
    recomp_overlay_add_control(text, 1u, "R", '\0', NULL, "Reset");
    recomp_overlay_add_control(text, 1u, "\\", '\0', NULL, "Fighter");
    recomp_overlay_add_control(text, 1u, "P", '\0', NULL, "Freeze");
    recomp_overlay_add_control(text, 1u, ".", '\0', NULL, "Step");
    recomp_overlay_add_control(text, 1u, "H", '\0', NULL, "Hide UI");
    recomp_overlay_add_control(text, 1u, "F12", '\0', NULL, "Shot");
    if (state.photo)
        recomp_overlay_add_control(text, 1u, b_name != NULL ? b_name : "Esc",
            b_name != NULL ? '/' : '\0', b_name != NULL ? "Esc" : NULL, "Exit");
    else
        recomp_overlay_add_control(text, 1u, "F1", '\0', NULL, "Off");
}

static void hint_panel(void)
{
    RecompOverlayText text;
    recomp_overlay_clear(&text);
    if (state.active && !state.ui_hidden) {
        const float speed_mult = recomp_free_camera_speed_multiplier(&state.speed);

        text.camera.active = true;
        text.camera.photo_mode = state.photo;
        text.camera.has_camera = state.started;
        text.camera.frozen = recomp_scene_freeze_active();
        text.camera.speed_step = state.speed.step;
        text.camera.speed_step_count = RECOMP_FREE_CAMERA_SPEED_COUNT;
        text.camera.speed_multiplier = speed_mult;

        if (state.started) {
            const float fov = state.camera.fov;
            float fov_norm = 0.0f;
            if (isfinite(fov) && fov > RECOMP_FREE_CAMERA_FOV_MIN) {
                fov_norm = logf(fov / RECOMP_FREE_CAMERA_FOV_MIN) /
                    logf(RECOMP_FREE_CAMERA_FOV_MAX / RECOMP_FREE_CAMERA_FOV_MIN);
                if (fov_norm < 0.0f) fov_norm = 0.0f;
                if (fov_norm > 1.0f) fov_norm = 1.0f;
            }
            text.camera.camera_index = (state.object - CAMERA_FIRST) / CAMERA_STRIDE + 1u;
            text.camera.fov_deg = (int)lroundf(fov * 57.29578f);
            text.camera.fov_norm = fov_norm;
            text.camera.roll_deg = (int)lroundf(state.camera.roll * 57.29578f);
        }

        if (state.controller_hints > 0) populate_controller_controls(&text);
        else populate_keyboard_controls(&text);
    }
    recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &text);
}

/* The input host presses pad buttons for some keys (by default A S Z X Q W E
   R, the arrows, Return, Backspace). The camera reads keys itself, so it
   leaves their buttons out while they are down: otherwise S would press Y
   and reset the view, and A would press X and change camera. */
static void leave_out_keys(RecompInputGamepad *g)
{
    RecompInputGamepad keys;
    recomp_input_host_keyboard_buttons(&keys);
    g->buttons &= (uint16_t)~keys.buttons;
    for (unsigned i = 0; i < RECOMP_INPUT_ANALOG_BUTTON_COUNT; ++i)
        if (keys.analog_buttons[i] != 0u) g->analog_buttons[i] = 0u;
}

static bool any_key(void)
{
    for (int k = 0; k < RECOMP_INPUT_HOST_KEY_COUNT; ++k)
        if (recomp_input_host_key((RecompInputHostKey)k)) return true;
    return false;
}

/* Every pad and keyboard sample (input_host_win32.c), and once a frame from
   the freeze: the toggle and freeze keys, and while flying the camera's
   controls; the game is then handed a still pad. The right stick's click
   comes apart from the pad, since the input host keeps it from the game. */
static void capture(uint32_t port, RecompInputGamepad *g, uint16_t stick_clicks)
{
    const uint32_t kb_port = recomp_input_host_keyboard_port();
    /* A driving pad that went away hands the camera back to port 0, in photo
       mode or after it, so the keyboard can still leave. */
    if (state.port != 0u && state.port != kb_port && !recomp_input_host_pad_connected(state.port)) {
        state.port = 0u;
        if (kb_port == 0u) {
            state.photo_b_held = state.key_b_held;
            state.key_b_held = false;
        }
    }
    if (port != state.port) {
        /* The keyboard's port carries its buttons: with another pad driving,
           the key bound to B still leaves photo mode, and stays from the game
           while held after. */
        if (port == kb_port) {
            RecompInputGamepad keys;
            recomp_input_host_keyboard_buttons(&keys);
            const bool key_b = pressed(&keys, RECOMP_INPUT_ANALOG_B);
            if (state.photo && key_b) {
                state.photo_leave = true;
                state.key_b_held = true;
            }
            if (state.key_b_held && !key_b) state.key_b_held = false;
            if (state.key_b_held) g->analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
        }
        if (state.active) memset(g, 0, sizeof *g);
        return;
    }
    /* Not flying, the game still gets the keys' buttons. Only the keyboard's port has them. */
    RecompInputGamepad raw = *g;
    if (port == kb_port) leave_out_keys(g);
    const bool l3 = (stick_clicks & XBOX_LEFT_THUMB) != 0u;
    const bool r3 = (stick_clicks & XBOX_RIGHT_THUMB) != 0u;
    bool any_pad = g->buttons != 0u || stick_clicks != 0u || stick(g->thumb_lx) || stick(g->thumb_ly) ||
        stick(g->thumb_rx) || stick(g->thumb_ry);
    for (unsigned i = 0; i < 8u && !any_pad; ++i) any_pad = pressed(g, i);
    if (state.controller_hints < 0) {
        const char *deck = getenv("SteamDeck");
        state.controller_hints = deck != NULL && strcmp(deck, "1") == 0;
    }
    if (any_key()) state.controller_hints = 0;
    else if (any_pad) state.controller_hints = 1;
#define KEY(name) recomp_input_host_key(RECOMP_INPUT_HOST_KEY_##name)

    const bool r3_press = r3 && !state.r3_held;
    state.r3_held = r3;
    const bool toggle_keys = KEY(F1) || KEY(GRAVE);
    const bool in_fight = recomp_free_camera_in_fight_mode();
    if (!in_fight) {
        if (state.active) set_active(false);
        else if (recomp_scene_freeze_active()) {
            recomp_scene_freeze_set(false);
            recomp_scene_freeze_set_overlay_hidden(false);
        }
    }
    if (in_fight && ((toggle_keys && !state.toggle_held) || r3_press)) {
        if (state.photo || state.active) state.photo_leave = true;
        /* A 2D screen builds no camera: photo mode there would freeze it with
           nothing to fly. A P-paused scene builds none either. */
        else if (recomp_scene_freeze_active() || camera_building(recomp_d3d8_swap_counter()))
            recomp_free_camera_enter_photo(false, 0u);
    }
    state.toggle_held = toggle_keys;

    /* Photo mode leaves with Back (B) or Escape, and gives the camera back.
       B is read from before the keys' buttons were left out, so the key that
       presses it (X by default, otherwise zoom out) leaves too. */
    if (state.photo && (KEY(ESCAPE) || pressed(&raw, RECOMP_INPUT_ANALOG_B))) state.photo_leave = true;
    if (state.photo && pressed(&raw, RECOMP_INPUT_ANALOG_B)) state.photo_b_held = true;

    const float roll_stick = state.active ? stick(g->thumb_rx) : 0.0f;
    const bool shoulder_down = pressed(g, RECOMP_INPUT_ANALOG_WHITE);
    const bool shoulder = state.active && shoulder_down;
    const bool dpad_up = (g->buttons & XBOX_DPAD_UP) != 0u;
    const bool dpad_down = (g->buttons & XBOX_DPAD_DOWN) != 0u;

    /* Speed gears: L3/LS cycles up, LB/L1 + D-pad Up/Down or -/+ step down/up. */
    if (recomp_free_camera_speed_step(&state.speed, state.active, l3,
            KEY(EQUALS) || (shoulder && dpad_up), KEY(MINUS) || (shoulder && dpad_down))) {
        apply_speed();
        hint_panel();
    }

    /* The keys and the d-pad the camera reads itself, gathered before the pad
       goes back to the game below: they do nothing while it is away. While
       the left shoulder is held, D-pad up/down step speed instead of FOV. */
    const RecompFreeCameraKeys keys = {
        .active = state.active,
        .dpad_up = !shoulder && dpad_up,
        .dpad_down = !shoulder && dpad_down,
        .zoom_in = KEY(Z),
        .zoom_out = KEY(X),
        .roll_right = KEY(RIGHT_BRACKET),
        .roll_left = KEY(LEFT_BRACKET),
    };
    float zoom, roll;
    recomp_free_camera_keys(&keys, &zoom, &roll);

    /* P pauses only in offline fight modes; START only while flying. */
    const bool freeze = (in_fight && KEY(P)) || (state.active && (g->buttons & XBOX_START));
    if (freeze && !state.freeze_held) {
        const bool pause = !recomp_scene_freeze_active();
        recomp_scene_freeze_set(pause);
        if (!pause && !state.active) recomp_scene_freeze_set_overlay_hidden(false);
    }
    state.freeze_held = freeze;
    const bool paused = recomp_scene_freeze_active();

    /* H hides on press anywhere. The left shoulder rolls with the right stick
       or steps speed with D-pad up/down while held, and hides the UI on release
       only when neither modifier action ran during that hold. */
    const bool hide_key = (state.active || paused) && KEY(H);
    if (hide_key && !state.overlay_held) toggle_ui_hidden();
    state.overlay_held = hide_key;
    const bool shoulder_modified = roll_stick != 0.0f || (shoulder && (dpad_up || dpad_down));
    if (recomp_free_camera_shoulder(&state.shoulder, state.active, shoulder_down, shoulder_modified))
        toggle_ui_hidden();

    /* A step press moves one frame; held, it steps every frame after a while. */
    const bool step = (state.active || paused) && (KEY(PERIOD) || (state.active && pressed(g, RECOMP_INPUT_ANALOG_BLACK)));
    const uint64_t now = SDL_GetTicks();
    if (step && !state.step_held) { recomp_scene_freeze_step(); state.step_since = now; }
    else if (step && now - state.step_since >= STEP_REPEAT_AFTER_MS) recomp_scene_freeze_step();
    state.step_held = step;

    /* F12 anywhere, the d-pad's right while flying (the right arrow, which
       also presses it, is left out above). */
    const bool shot = KEY(F12) || (state.active && (g->buttons & XBOX_DPAD_RIGHT));
    if (shot && !state.shot_held) recomp_screenshot_request();
    state.shot_held = shot;

    /* Sampled while the camera is away too, so a drag never spans it. */
    float dx, dy;
    const bool dragging = recomp_input_host_mouse_drag(&dx, &dy);
    if (!state.active) {
        if (state.photo_b_held && raw.analog_buttons[RECOMP_INPUT_ANALOG_B] == 0u) state.photo_b_held = false; /* fully up */
        if (state.photo_b_held) raw.analog_buttons[RECOMP_INPUT_ANALOG_B] = 0u;
        else if (state.port != 0u) {
            state.port = 0u;
            if (kb_port == 0u) {
                state.photo_b_held = state.key_b_held; /* a key B still down stays from the game */
                state.key_b_held = false;
            }
        }
        *g = raw;
        return;
    }

    const bool cycle = KEY(C) || pressed(g, RECOMP_INPUT_ANALOG_X);
    if (cycle && !state.cycle_held) state.cycle_pending = true;
    state.cycle_held = cycle;
    const bool reset = KEY(R) || pressed(g, RECOMP_INPUT_ANALOG_Y);
    if (reset && !state.reset_held) state.reset_pending = true;
    state.reset_held = reset;
    /* \ or the d-pad's left (the left arrow, which also presses it, is left
       out above). */
    const bool aim = KEY(BACKSLASH) || (g->buttons & XBOX_DPAD_LEFT);
    if (aim && !state.aim_held) {
        state.aim_fighter = (int)(state.aim_next++ % FIGHTERS);
        fprintf(stderr, "recomp free camera: turning to fighter %d\n", state.aim_fighter);
    }
    state.aim_held = aim;

    RecompFreeCameraControls c;
    memset(&c, 0, sizeof c);
    c.move[0] = stick(g->thumb_lx);
    c.move[2] = stick(g->thumb_ly);
    /* The left shoulder turns the right stick's X from looking into rolling;
       its Y still pitches. */
    if (shoulder) c.roll = roll_stick;
    else c.look[0] = roll_stick;
    c.look[1] = stick(g->thumb_ry);
    c.move[1] = (g->analog_buttons[RECOMP_INPUT_ANALOG_RTRIG] - g->analog_buttons[RECOMP_INPUT_ANALOG_LTRIG]) / 255.0f;
    c.fast = pressed(g, RECOMP_INPUT_ANALOG_A);
    c.slow = !state.photo && pressed(g, RECOMP_INPUT_ANALOG_B);
    if (KEY(D)) c.move[0] += 1.0f;
    if (KEY(A)) c.move[0] -= 1.0f;
    if (KEY(W)) c.move[2] += 1.0f;
    if (KEY(S)) c.move[2] -= 1.0f;
    if (KEY(E)) c.move[1] += 1.0f;
    if (KEY(Q)) c.move[1] -= 1.0f;
    if (KEY(RIGHT)) c.look[0] += 1.0f;
    if (KEY(LEFT)) c.look[0] -= 1.0f;
    if (KEY(UP)) c.look[1] += 1.0f;
    if (KEY(DOWN)) c.look[1] -= 1.0f;
    c.zoom = zoom;
    c.roll += roll;
    c.fast |= KEY(SHIFT);
    c.slow |= KEY(CONTROL);
#undef KEY
    /* A right-mouse drag over the game turns the camera, by the pixels moved. */
    if (dragging) {
        const float scale = MOUSE_RADIANS_PER_PIXEL * (state.camera.fov > 0.0f ? state.camera.fov : 1.0f);
        c.turn[0] += dx * scale;
        c.turn[1] -= dy * scale;
    }
    /* Turns from several samples in one frame add up until the camera steps. */
    c.turn[0] += state.controls.turn[0];
    c.turn[1] += state.controls.turn[1];
    state.controls = c;
    memset(g, 0, sizeof *g);
}

/* While frozen the game stops polling; the freeze calls this once a frame. */
static void frozen_frame(uint32_t frame)
{
    /* Back with no camera build to hand the camera back in (a 2D screen, or the
       scene stopped building): leave here, or the frozen scene never thaws.
       Never invoke photo_exit_hook from this fiber-switch callback. */
    if (state.photo_leave && !camera_building(frame)) {
        state.photo_from_pause = false;
        leave_photo();
    }
    RecompInputGamepad pad;
    const uint32_t kb_port = recomp_input_host_keyboard_port();
    recomp_input_host_sample(state.port, &pad);
    /* The keyboard rides on its own port's sample; port 0 also finds an unplugged driver. */
    if (kb_port != state.port) recomp_input_host_sample(kb_port, &pad);
    if (state.port != 0u && kb_port != 0u) recomp_input_host_sample(0u, &pad);
    hint_panel();
}

static bool begin_from(uint32_t object)
{
    if (!recomp_free_camera_flight_begin(&state.camera, object, &state.game_roll)) return false;
    state.camera.speed *= SPEED_SCALE;
    state.base_speed = state.camera.speed;
    state.home = state.camera;
    apply_speed();
    state.started = true;
    state.object = object;
    state.stepped_seconds = seconds_now();
    fprintf(stderr, "recomp free camera: flying camera %u\n", (object - CAMERA_FIRST) / CAMERA_STRIDE);
    return true;
}

/* The next object built in the last frame after the one flown, if any. */
static uint32_t next_built(uint32_t object)
{
    const uint32_t index = (object - CAMERA_FIRST) / CAMERA_STRIDE;
    for (uint32_t k = 1; k <= CAMERA_COUNT; ++k) {
        const uint32_t i = (index + k) % CAMERA_COUNT;
        if (state.built_last & (1u << i)) return CAMERA_FIRST + i * CAMERA_STRIDE;
    }
    return object;
}

/* 0x000399D0, the camera build: the object is in ESI. */
static void camera_build(void)
{
    /* Installed for every boot: PC Settings can turn the camera on and off and
       a Live logon takes it away. */
    if (state.online || !enabled()) {
        sub_000399D0();
        return;
    }
    state.last_build_frame = recomp_d3d8_swap_counter();
    state.build_seen = true;
    /* Photo mode left last sample: hand the camera back, thaw and restore the
       HUD, and, from the pause menu's entry, bring the pause menu back. */
    if (state.photo_leave) {
        leave_photo();
        sub_000399D0();
        return;
    }
    const bool in_fight = recomp_free_camera_in_fight_mode();
    if (state.active && !in_fight) {
        set_active(false);
        sub_000399D0();
        return;
    }
    const uint32_t object = recomp_runtime.registers.esi;
    ++state.builds;
    if (state.take_at && state.builds == state.take_at && !state.active && in_fight) set_active(true);
    if (state.freeze_at && recomp_d3d8_swap_counter() >= state.freeze_at) {
        state.freeze_at = 0;
        fprintf(stderr, "recomp free camera: freezing at build %lu, frame %u\n", state.builds, recomp_d3d8_swap_counter());
        recomp_scene_freeze_set(true);
        const char *hide = getenv("RECOMP_FREE_CAMERA_HIDE");
        if (hide && *hide == '1') {
            recomp_scene_freeze_set_overlay_hidden(true);
            state.ui_hidden = true;
        }
    }
    /* Test hook: RECOMP_FREE_CAMERA_PHOTO_EXIT_AT=<frame> leaves photo mode at
       that presented frame, as Back or Escape does. */
    if (state.photo_exit_at != 0u && recomp_d3d8_swap_counter() >= state.photo_exit_at && state.photo) {
        state.photo_exit_at = 0u;
        state.photo_leave = true;
        fprintf(stderr, "recomp free camera: leaving photo mode at frame %u\n", recomp_d3d8_swap_counter());
    }
    /* Test hook: RECOMP_FREE_CAMERA_TEST_AT=<frame> requests a screenshot and
       turns the camera to the next fighter. */
    static long test_at = -2;
    if (test_at == -2) { const char *t = getenv("RECOMP_FREE_CAMERA_TEST_AT"); test_at = t ? atol(t) : -1; }
    if (test_at >= 0 && recomp_d3d8_swap_counter() >= (uint32_t)test_at) {
        test_at = -1;
        recomp_screenshot_request();
        if (state.active) state.aim_fighter = (int)(state.aim_next++ % FIGHTERS);
        fprintf(stderr, "recomp free camera: test screenshot requested\n");
    }
    const bool ours = object >= CAMERA_FIRST && object < CAMERA_FIRST + CAMERA_COUNT * CAMERA_STRIDE &&
        (object - CAMERA_FIRST) % CAMERA_STRIDE == 0u;
    if (ours) {
        const uint32_t frame = recomp_d3d8_swap_counter();
        if (frame != state.built_frame) {
            /* The one flown was not built in the last frame that built any: take the next one built. */
            if (state.started && !(state.built_now & (1u << ((state.object - CAMERA_FIRST) / CAMERA_STRIDE)))) {
                recomp_free_camera_flight_leave(&state.object, &state.started, &state.game_roll, 0u);
            }
            state.built_last = state.built_now;
            state.built_now = 0;
            state.built_frame = frame;
        }
        state.built_now |= 1u << ((object - CAMERA_FIRST) / CAMERA_STRIDE);
    }
    if (state.active && ours && state.started && state.cycle_pending && object == state.object) {
        state.cycle_pending = false;
        const uint32_t next = next_built(object);
        if (next != object) recomp_free_camera_flight_leave(&state.object, &state.started, &state.game_roll, next);
    }
    if (state.active && ours && (state.object == 0u || state.object == object)) {
        if (!state.started) begin_from(object);
        if (state.started && state.object == object) {
            if (state.reset_pending) {
                state.reset_pending = false;
                state.camera = state.home;
                apply_speed();
            }
            if (state.aim_fighter >= 0) {
                float hips[16];
                recomp_guest_load(hips, FIGHTER_BONES + (uint32_t)state.aim_fighter * FIGHTER_BONES_STRIDE, sizeof hips);
                if (isfinite(hips[12]) && hips[15] == 1.0f && (hips[12] != 0.0f || hips[13] != 0.0f || hips[14] != 0.0f))
                    recomp_free_camera_look_at(&state.camera, hips + 12);
                state.aim_fighter = -1;
            }
            const double now = seconds_now();
            double seconds = now - state.stepped_seconds;
            if (!(seconds > 0.0) || seconds > MAX_STEP_SECONDS) seconds = FRAME_SECONDS;
            state.stepped_seconds = now;
            recomp_free_camera_step(&state.camera, state.drifting ? &state.drift : &state.controls, (float)seconds);
            state.controls.turn[0] = state.controls.turn[1] = 0.0f;
            float target[3];
            recomp_free_camera_target(&state.camera, target);
            recomp_free_camera_object_store(object, state.camera.position, target,
                state.camera.fov, state.camera.roll);
            recomp_free_camera_apply_near_plane();
            if (!recomp_scene_freeze_active()) hint_panel();
        }
    }
    sub_000399D0();
}

/* 0x0014B4D0 / 0x0014B5E0 / 0x0014B690 (cdecl): stage camera-occlusion fade
   tests. While flying, report clear so walls and pillars do not fade out. */
static void stage_mesh_blocks_segment(void)
{
    if (flying_hooks_active()) {
        recomp_runtime.registers.esp += 4u;
        recomp_runtime.registers.eax = 1u;
        return;
    }
    sub_0014B4D0();
}

static void stage_mesh_near_point(void)
{
    if (flying_hooks_active()) {
        recomp_runtime.registers.esp += 4u;
        recomp_runtime.registers.eax = 0u;
        return;
    }
    sub_0014B5E0();
}

static void stage_cylinder_occlusion(void)
{
    if (flying_hooks_active()) {
        uint32_t entries = 0u;
        int32_t count = 0;
        recomp_guest_load(&entries, recomp_runtime.registers.esp + 4u, sizeof entries);
        recomp_guest_load(&count, recomp_runtime.registers.esp + 8u, sizeof count);
        recomp_free_camera_clear_cylinders(entries, count);
        recomp_runtime.registers.esp += 4u;
        recomp_runtime.registers.eax = 0u;
        return;
    }
    sub_0014B690();
}

RecompFunction recomp_free_camera_lookup_manual(uint32_t guest_address)
{
    /* Routed for every boot, so a cached lookup sees a later online switch;
       each wrapper checks the state itself. */
    if (!state.installed) return NULL;
    if (guest_address == CAMERA_BUILD) return camera_build;
    if (guest_address == STAGE_MESH_BLOCKS_SEGMENT) return stage_mesh_blocks_segment;
    if (guest_address == STAGE_MESH_NEAR_POINT) return stage_mesh_near_point;
    if (guest_address == STAGE_CYLINDER_OCCLUSION) return stage_cylinder_occlusion;
    return NULL;
}
