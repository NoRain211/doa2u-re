/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_INPUT_BINDINGS_H
#define DOA2U_RECOMP_INPUT_BINDINGS_H

#include "input_host_win32.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Host pad button sources a binding can take, indexed in private/controller.json
   order. input_host_win32.c maps each entry to its SDL gamepad button or axis. */
enum {
    RECOMP_INPUT_PAD_SOURCE_A,
    RECOMP_INPUT_PAD_SOURCE_B,
    RECOMP_INPUT_PAD_SOURCE_X,
    RECOMP_INPUT_PAD_SOURCE_Y,
    RECOMP_INPUT_PAD_SOURCE_BACK,
    RECOMP_INPUT_PAD_SOURCE_START,
    RECOMP_INPUT_PAD_SOURCE_LB,
    RECOMP_INPUT_PAD_SOURCE_RB,
    RECOMP_INPUT_PAD_SOURCE_LT,
    RECOMP_INPUT_PAD_SOURCE_RT,
    RECOMP_INPUT_PAD_SOURCE_LS,
    RECOMP_INPUT_PAD_SOURCE_RS,
    RECOMP_INPUT_PAD_SOURCE_UP,
    RECOMP_INPUT_PAD_SOURCE_DOWN,
    RECOMP_INPUT_PAD_SOURCE_LEFT,
    RECOMP_INPUT_PAD_SOURCE_RIGHT,
    RECOMP_INPUT_PAD_SOURCE_MISC,
    RECOMP_INPUT_PAD_SOURCE_P1,
    RECOMP_INPUT_PAD_SOURCE_P2,
    RECOMP_INPUT_PAD_SOURCE_P3,
    RECOMP_INPUT_PAD_SOURCE_P4,
    RECOMP_INPUT_PAD_SOURCE_TOUCHPAD,
    RECOMP_INPUT_PAD_SOURCE_COUNT
};

typedef enum RecompInputPadFamily {
    RECOMP_INPUT_PAD_FAMILY_XBOX = 0,
    RECOMP_INPUT_PAD_FAMILY_PS3 = 3,
    RECOMP_INPUT_PAD_FAMILY_PS4 = 4,
    RECOMP_INPUT_PAD_FAMILY_PS5 = 5,
} RecompInputPadFamily;

/* Display label for a source under the given pad family (PlayStation names its
   own face, shoulder, trigger, stick and start/back buttons). */
const char *recomp_input_bindings_source_label(RecompInputPadFamily family, bool pad, int source);

/* Applies pad bindings (per-model set when present, else shared) to sampled
   host source values and writes into gamepad. */
void recomp_input_bindings_apply_pad(
    const char *pad_id,
    const uint8_t source_values[RECOMP_INPUT_PAD_SOURCE_COUNT],
    RecompInputGamepad *gamepad);

/* Applies keyboard bindings using is_pressed(vk) and writes into gamepad. */
void recomp_input_bindings_apply_keyboard(
    bool (*is_pressed)(int key),
    RecompInputGamepad *gamepad);

#ifdef __cplusplus
}
#endif

#endif
