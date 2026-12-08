/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_object.h"
#include "runtime.h"

#include <math.h>

enum {
    /* g_camera_near_plane: game default 0.3 (~30 cm) clips close-ups and feeds
       view-cone sphere culling. */
    CAMERA_NEAR_PLANE = 0x00879C00u,
    /* Title screen (state 1, attract scene 2) and main/title menu (state 4,
       frontend scene 0 in g_frontend_scene_table 0x00442190). */
    GAME_MODE_STATE = 0x008A56D0u,
    GAME_MODE_STATE_TITLE_ATTRACT = 1u,
    GAME_MODE_STATE_FRONTEND = 4u,
    FRONTEND_SCENE_CURRENT = 0x00DF5DD8u,
    FRONTEND_SCENE_TABLE_PTR = 0x00DF5E08u,
    FRONTEND_SCENE_TABLE_MAIN = 0x00442190u,
    FRONTEND_SCENE_MAIN_MENU = 0u,
    ATTRACT_ACTIVE = 0x0087F58Cu,
    ATTRACT_SCENE = 0x0087F590u,
    ATTRACT_SCENE_TITLE = 2u,
    /* Stage cylinder occlusion entry layout (0x0014B690). */
    CYLINDER_STRIDE = 0x20u,
    CYLINDER_ALPHA = 0x18u,
    CYLINDER_OCCLUDED = 0x1Cu,
    CYLINDER_MAX_COUNT = 1024,
};

static const float FREE_CAMERA_NEAR_PLANE = 0.03f;
static const float DEFAULT_NEAR_PLANE = 0.3f;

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

void recomp_free_camera_near_plane_apply(RecompFreeCameraNearPlane *near_plane)
{
    float current = 0.0f;
    recomp_guest_load(&current, CAMERA_NEAR_PLANE, sizeof current);
    if (!near_plane->saved) {
        near_plane->value = isfinite(current) && current > 0.0f ? current : DEFAULT_NEAR_PLANE;
        near_plane->saved = true;
    }
    const float tight = FREE_CAMERA_NEAR_PLANE;
    recomp_guest_store(CAMERA_NEAR_PLANE, &tight, sizeof tight);
}

void recomp_free_camera_near_plane_restore(RecompFreeCameraNearPlane *near_plane)
{
    if (!near_plane->saved) return;
    recomp_guest_store(CAMERA_NEAR_PLANE, &near_plane->value, sizeof near_plane->value);
    near_plane->saved = false;
}

bool recomp_free_camera_on_title_menu(void)
{
    uint8_t mode_state = 0u;
    recomp_guest_load(&mode_state, GAME_MODE_STATE, sizeof mode_state);
    if (mode_state == GAME_MODE_STATE_FRONTEND) {
        uint8_t scene = 0xffu;
        uint32_t table = 0u;
        recomp_guest_load(&scene, FRONTEND_SCENE_CURRENT, sizeof scene);
        recomp_guest_load(&table, FRONTEND_SCENE_TABLE_PTR, sizeof table);
        return scene == FRONTEND_SCENE_MAIN_MENU && table == FRONTEND_SCENE_TABLE_MAIN;
    }
    if (mode_state == GAME_MODE_STATE_TITLE_ATTRACT) {
        uint8_t active = 0u, scene = 0u;
        recomp_guest_load(&active, ATTRACT_ACTIVE, sizeof active);
        recomp_guest_load(&scene, ATTRACT_SCENE, sizeof scene);
        return active != 0u && scene == ATTRACT_SCENE_TITLE;
    }
    return false;
}

void recomp_free_camera_clear_cylinders(uint32_t entries, int32_t count)
{
    if (entries == 0u || count <= 0 || count > CYLINDER_MAX_COUNT) return;
    const float opaque = 1.0f;
    const uint32_t clear = 0u;
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t base = entries + (uint32_t)i * CYLINDER_STRIDE;
        recomp_guest_store(base + CYLINDER_ALPHA, &opaque, sizeof opaque);
        recomp_guest_store(base + CYLINDER_OCCLUDED, &clear, sizeof clear);
    }
}
