/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "free_camera_input.h"

void recomp_free_camera_keys(const RecompFreeCameraKeys *keys,
    float *zoom, float *roll)
{
    float z = 0.0f, r = 0.0f;

    if (keys->active) {
        if (keys->zoom_in) z += 1.0f;
        if (keys->zoom_out) z -= 1.0f;
        /* The d-pad's up / down too; the arrow keys press it but are left out
           before this, so they only look. */
        if (keys->dpad_up) z += 1.0f;
        if (keys->dpad_down) z -= 1.0f;
        if (keys->roll_right) r += 1.0f;
        if (keys->roll_left) r -= 1.0f;
    }
    *zoom = z;
    *roll = r;
}

static const float SPEED_STEPS[RECOMP_FREE_CAMERA_SPEED_COUNT] = {
    0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f, 16.0f
};

bool recomp_free_camera_shoulder(RecompFreeCameraShoulder *shoulder,
    bool active, bool held, bool modified)
{
    if (!active) {
        /* Away: a hold now must not hide once the camera takes over. */
        shoulder->held = shoulder->modified = false;
        shoulder->stale = held;
        return false;
    }
    if (held) {
        if (modified) shoulder->modified = true;
        shoulder->held = true;
        return false;
    }
    /* Let go: hide only when no chord ran and the hold began while flying. */
    const bool hide = shoulder->held && !shoulder->modified && !shoulder->stale;
    shoulder->held = shoulder->modified = shoulder->stale = false;
    return hide;
}

void recomp_free_camera_speed_reset(RecompFreeCameraSpeed *speed)
{
    speed->step = RECOMP_FREE_CAMERA_SPEED_DEFAULT;
    speed->cycle_held = speed->up_held = speed->down_held = false;
}

float recomp_free_camera_speed_multiplier(const RecompFreeCameraSpeed *speed)
{
    const unsigned i = speed->step < RECOMP_FREE_CAMERA_SPEED_COUNT
        ? speed->step : RECOMP_FREE_CAMERA_SPEED_DEFAULT;
    return SPEED_STEPS[i];
}

bool recomp_free_camera_speed_step(RecompFreeCameraSpeed *speed,
    bool active, bool cycle, bool up, bool down)
{
    const bool cycle_press = cycle && !speed->cycle_held;
    const bool up_press = up && !speed->up_held;
    const bool down_press = down && !speed->down_held;
    speed->cycle_held = cycle;
    speed->up_held = up;
    speed->down_held = down;
    if (!active) return false;

    const unsigned before = speed->step;
    if (cycle_press) {
        speed->step = (speed->step + 1u) % RECOMP_FREE_CAMERA_SPEED_COUNT;
    }
    if (up_press && speed->step + 1u < RECOMP_FREE_CAMERA_SPEED_COUNT) {
        ++speed->step;
    }
    if (down_press && speed->step > 0u) {
        --speed->step;
    }
    return speed->step != before;
}
