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

/* The left shoulder's hold: while held it modifies the right stick (roll) or
   d-pad (speed step), and it hides the overlay when let go only if that hold
   triggered neither modifier. A hold that began while the camera was away
   (`stale`) hides nothing. */
typedef struct RecompFreeCameraShoulder {
    bool held, modified, stale;
} RecompFreeCameraShoulder;

/* One sample of the shoulder as the pad has it, whether or not the camera
   flies, and whether a shoulder-chord action ran this sample. Returns true
   when the release hides the overlay. */
bool recomp_free_camera_shoulder(RecompFreeCameraShoulder *shoulder,
    bool active, bool held, bool modified);

/* Discrete flight speed gears: 0.25x through 16x (default index 2 = 1x). */
enum {
    RECOMP_FREE_CAMERA_SPEED_COUNT = 7u,
    RECOMP_FREE_CAMERA_SPEED_DEFAULT = 2u,
};

typedef struct RecompFreeCameraSpeed {
    unsigned step;
    bool cycle_held, up_held, down_held;
} RecompFreeCameraSpeed;

void recomp_free_camera_speed_reset(RecompFreeCameraSpeed *speed);
float recomp_free_camera_speed_multiplier(const RecompFreeCameraSpeed *speed);
/* Advances the speed gear on rising edges of cycle (wrapping), up, or down
   (clamped). Tracks held edges even while inactive so stale holds do not fire
   on entry. Returns true when `speed->step` changed. */
bool recomp_free_camera_speed_step(RecompFreeCameraSpeed *speed,
    bool active, bool cycle, bool up, bool down);

#ifdef __cplusplus
}
#endif

#endif
