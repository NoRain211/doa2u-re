/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FREE_CAMERA_OBJECT_H
#define DOA2U_RECOMP_FREE_CAMERA_OBJECT_H

#include "free_camera.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DOA2U keeps five camera objects of 0xCE0 bytes from 0x00805F70. The game's
   camera logic sets the eye at +0x00, the target at +0x10 and the vertical
   field of view at +0x30 (radians for the angles), and keeps a working copy at
   +0xA8, +0xB8, +0xD8 and +0xDC that 0x000399D0 builds the frame's view and
   projection matrices from. The roll at +0x34 may be the game's too: the free
   camera restores what it held there whether or not the game writes one. */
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

/* The rolls an object held when the free camera took it up: +0x34 and the
   working copy at +0xDC, each given back as it was. */
typedef struct RecompFreeCameraGameRoll {
    float roll, build_roll;
} RecompFreeCameraGameRoll;

/* Starts the free camera level from `object`'s eye, target and field of view,
   and saves the object's rolls in `saved` for recomp_free_camera_flight_leave.
   False when recomp_free_camera_begin refuses the view. */
bool recomp_free_camera_flight_begin(RecompFreeCamera *camera, uint32_t object,
    RecompFreeCameraGameRoll *saved);

/* The object the free camera flies, kept where free_camera_adapter.c has it:
   `object` (0 for the next one built) and `started` (the next build writes the
   free camera). An object the camera stops flying gets its `saved` rolls back,
   so the game's own build draws the roll it had. `next`, another object or 0,
   is the one taken up after it. */
void recomp_free_camera_flight_leave(uint32_t *object, bool *started,
    const RecompFreeCameraGameRoll *saved, uint32_t next);

/* The game's near clip plane (g_camera_near_plane, 0x00879C00, default 0.3)
   saved while the free camera tightens it to 0.03 (~3 cm) for close-ups. */
typedef struct RecompFreeCameraNearPlane {
    bool saved;
    float value;
} RecompFreeCameraNearPlane;

void recomp_free_camera_near_plane_apply(RecompFreeCameraNearPlane *near_plane);
void recomp_free_camera_near_plane_restore(RecompFreeCameraNearPlane *near_plane);

/* True while in a fight mode (g_game_mode_state 0x008A56D0 == 5); false on
   menus, the title screen, attract loop and other non-fight states. */
bool recomp_free_camera_in_fight_mode(void);

/* Marks every entry in a stage cylinder-occlusion table (0x0014B690, stride
   0x20: +0x18 alpha, +0x1c occluded flag) opaque and unoccluded while flying. */
void recomp_free_camera_clear_cylinders(uint32_t entries, int32_t count);

#ifdef __cplusplus
}
#endif

#endif
