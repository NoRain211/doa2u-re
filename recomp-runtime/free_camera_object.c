/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_object.h"
#include "runtime.h"

/* Gives a camera object back level, which is what +0xDC held every frame
   before the free camera had a roll of its own. */
static void level(uint32_t object)
{
    const float roll = 0.0f;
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

void recomp_free_camera_flight_leave(uint32_t *object, bool *started, uint32_t next)
{
    /* `next` is another object or 0, never the one flown. */
    if (*started) level(*object);
    *object = next;
    *started = false;
}
