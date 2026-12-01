/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera.h"
#include "free_camera_input.h"
#include "free_camera_object.h"
#include "runtime.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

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

/* The game's five camera objects, at their guest addresses: the test's memory
   where the runtime keeps the guest's. */
static uint8_t camera_objects[RECOMP_FREE_CAMERA_OBJECT_COUNT * RECOMP_FREE_CAMERA_OBJECT_STRIDE];

static uint8_t *object_bytes(uint32_t address, size_t size)
{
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
