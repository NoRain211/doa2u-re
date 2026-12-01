/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FREE_CAMERA_INPUT_H
#define DOA2U_RECOMP_FREE_CAMERA_INPUT_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the free camera reads itself from one sample of the pad and keyboard.
   The adapter gathers it, so a test can drive the choices without a game. */
typedef struct RecompFreeCameraKeys {
    /* The camera flies; while it does not, the pad is the game's and nothing
       here reaches the camera. */
    bool active;
    /* The pad's d-pad, after the arrow keys' presses are left out. */
    bool dpad_up, dpad_down;
    /* Z and X. */
    bool zoom_in, zoom_out;
    /* ] and [. */
    bool roll_right, roll_left;
} RecompFreeCameraKeys;

/* The zoom (positive narrows, up to 2: Z or X and the d-pad can agree) and
   roll (positive is the ] key's direction, up to 1) axes one sample asks for.
   Both are zero while the camera is away. */
void recomp_free_camera_keys(const RecompFreeCameraKeys *keys,
    float *zoom, float *roll);

/* The left shoulder's hold: while held it rolls with the right stick's X, and
   it hides the overlay when let go only if that hold did not roll. A hold that
   began while the camera was away (`stale`) hides nothing. */
typedef struct RecompFreeCameraShoulder {
    bool held, rolled, stale;
} RecompFreeCameraShoulder;

/* One sample of the shoulder as the pad has it, whether or not the camera
   flies, and the right stick's X. Returns true when the release hides the
   overlay. */
bool recomp_free_camera_shoulder(RecompFreeCameraShoulder *shoulder,
    bool active, bool held, float roll_stick);

#ifdef __cplusplus
}
#endif

#endif
