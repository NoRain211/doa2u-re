/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FREE_CAMERA_OBJECT_H
#define DOA2U_RECOMP_FREE_CAMERA_OBJECT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DOA2U keeps five camera objects of 0xCE0 bytes from 0x00805F70. The game's
   camera logic sets the eye at +0x00, the target at +0x10, the vertical field
   of view at +0x30 and the roll at +0x34 (both in radians), and keeps a
   working copy at +0xA8, +0xB8, +0xD8 and +0xDC that 0x000399D0 builds the
   frame's view and projection matrices from. */
enum {
    RECOMP_FREE_CAMERA_OBJECT_FIRST = 0x00805F70u,
    RECOMP_FREE_CAMERA_OBJECT_STRIDE = 0x0CE0u,
    RECOMP_FREE_CAMERA_OBJECT_COUNT = 5u,
    RECOMP_FREE_CAMERA_OBJECT_EYE = 0x00u,
    RECOMP_FREE_CAMERA_OBJECT_TARGET = 0x10u,
    RECOMP_FREE_CAMERA_OBJECT_FOV = 0x30u,
    RECOMP_FREE_CAMERA_OBJECT_ROLL = 0x34u,
    RECOMP_FREE_CAMERA_OBJECT_BUILD_EYE = 0xA8u,
    RECOMP_FREE_CAMERA_OBJECT_BUILD_TARGET = 0xB8u,
    RECOMP_FREE_CAMERA_OBJECT_BUILD_FOV = 0xD8u,
    RECOMP_FREE_CAMERA_OBJECT_BUILD_ROLL = 0xDCu,
};

/* Writes the free camera into a camera object and into its working copy: the
   eye, the target, the vertical field of view and the roll, as the shared
   model keeps them (radians for the angles). */
void recomp_free_camera_object_store(uint32_t object, const float eye[3],
    const float target[3], float fov, float roll);

/* The object the free camera flies, kept where free_camera_adapter.c has it:
   `object` (0 for the next one built) and `started` (the next build writes the
   free camera). An object the camera stops flying is given back level: the
   game's camera logic never wrote a roll, so one the free camera wrote would
   otherwise tilt the picture the game's own build draws. `next`, another
   object or 0, is the one taken up after it. */
void recomp_free_camera_flight_leave(uint32_t *object, bool *started, uint32_t next);

#ifdef __cplusplus
}
#endif

#endif
