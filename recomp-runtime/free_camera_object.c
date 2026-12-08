/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_object.h"
#include "runtime.h"

enum {
    /* g_game_mode_state: 5 while in a fight mode (game_mode_match_update:
       Story, Time Attack, Survival, Team Battle, Versus, Sparring, Watch,
       Replay). Menus, the title screen and the attract loop are outside 5. */
    GAME_MODE_STATE = 0x008A56D0u,
    GAME_MODE_STATE_MATCH = 5u,
};

void recomp_free_camera_object_store(uint32_t object, const float eye[3],
    const float target[3], float fov, float roll)
{
    /* The roll goes in as the model keeps it, positive for the ] key and the
       left shoulder with the right stick to the right. +0x34 is the object's
       and +0xDC the working copy 0x000399D0 rolls by; both take the same
       angle, as the eye, target and field of view do. Which way a positive
       angle tips the picture was not checked in a run. */
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_EYE, eye, 12);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_TARGET, target, 12);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_FOV, &fov, 4);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_ROLL, &roll, 4);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_BUILD_EYE, eye, 12);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_BUILD_TARGET, target, 12);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_BUILD_FOV, &fov, 4);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL, &roll, 4);
}

bool recomp_free_camera_flight_begin(RecompFreeCamera *camera, uint32_t object,
    RecompFreeCameraGameRoll *saved)
{
    float eye[3], target[3], fov;
    recomp_guest_load(eye, object + RECOMP_FREE_CAMERA_OBJECT_EYE, 12);
    recomp_guest_load(target, object + RECOMP_FREE_CAMERA_OBJECT_TARGET, 12);
    recomp_guest_load(&fov, object + RECOMP_FREE_CAMERA_OBJECT_FOV, 4);
    if (!recomp_free_camera_begin(camera, eye, target, fov)) return false; /* starts level */
    recomp_guest_load(&saved->roll, object + RECOMP_FREE_CAMERA_OBJECT_ROLL, 4);
    recomp_guest_load(&saved->build_roll, object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL, 4);
    return true;
}

void recomp_free_camera_flight_leave(uint32_t *object, bool *started,
    const RecompFreeCameraGameRoll *saved, uint32_t next)
{
    /* `next` is another object or 0, never the one flown. */
    if (*started) {
        recomp_guest_store(*object + RECOMP_FREE_CAMERA_OBJECT_ROLL, &saved->roll, 4);
        recomp_guest_store(*object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL, &saved->build_roll, 4);
    }
    *object = next;
    *started = false;
}

bool recomp_free_camera_in_fight_mode(void)
{
    uint8_t mode_state = 0u;
    recomp_guest_load(&mode_state, GAME_MODE_STATE, sizeof mode_state);
    return mode_state == GAME_MODE_STATE_MATCH;
}
