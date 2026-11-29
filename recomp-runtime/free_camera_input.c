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

bool recomp_free_camera_shoulder(RecompFreeCameraShoulder *shoulder,
    bool active, bool held, float roll_stick)
{
    if (held) {
        if (roll_stick != 0.0f) shoulder->rolled = true;
        shoulder->held = true;
        return false;
    }
    /* Let go: hide only when the hold did not roll, and only while the camera
       still flies, so taking it away with the shoulder down hides nothing. */
    const bool hide = shoulder->held && !shoulder->rolled && active;
    shoulder->held = false;
    shoulder->rolled = false;
    return hide;
}
