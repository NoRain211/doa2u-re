/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_object.h"
#include "runtime.h"

#include <math.h>

static void restore_roll(uint32_t object, float roll)
{
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_ROLL, &roll, 4);
    recomp_guest_store(object + RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL, &roll, 4);
}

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

bool recomp_free_camera_flight_begin(RecompFreeCamera *camera, uint32_t object, float *game_roll)
{
    float eye[3], target[3], fov, roll;
    recomp_guest_load(eye, object + RECOMP_FREE_CAMERA_OBJECT_EYE, 12);
    recomp_guest_load(target, object + RECOMP_FREE_CAMERA_OBJECT_TARGET, 12);
    recomp_guest_load(&fov, object + RECOMP_FREE_CAMERA_OBJECT_FOV, 4);
    recomp_guest_load(&roll, object + RECOMP_FREE_CAMERA_OBJECT_ROLL, 4);
    if (!recomp_free_camera_begin(camera, eye, target, fov)) return false;
    /* The camera keeps its roll in [-pi, pi], and a non-finite one would poison every
       frame it steps, so that starts level; the object gets back exactly what it held. */
    camera->roll = isfinite(roll) ? remainderf(roll, 6.28318530717959f) : 0.0f;
    *game_roll = roll;
    return true;
}

void recomp_free_camera_flight_leave(uint32_t *object, bool *started, float game_roll, uint32_t next)
{
    /* `next` is another object or 0, never the one flown. */
    if (*started) restore_roll(*object, game_roll);
    *object = next;
    *started = false;
}
