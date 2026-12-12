/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_INPUT_BINDINGS_H
#define DOA2U_RECOMP_INPUT_BINDINGS_H

#include "input_host_win32.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Host pad button sources a binding can take. pad_source_names in
   input_bindings.c and sdl_pad_sources in input_host_win32.c are indexed in
   this order. */
enum {
    RECOMP_INPUT_PAD_SOURCE_A, RECOMP_INPUT_PAD_SOURCE_B, RECOMP_INPUT_PAD_SOURCE_X, RECOMP_INPUT_PAD_SOURCE_Y,
    RECOMP_INPUT_PAD_SOURCE_BACK, RECOMP_INPUT_PAD_SOURCE_START, RECOMP_INPUT_PAD_SOURCE_LB, RECOMP_INPUT_PAD_SOURCE_RB,
    RECOMP_INPUT_PAD_SOURCE_LT, RECOMP_INPUT_PAD_SOURCE_RT, RECOMP_INPUT_PAD_SOURCE_LS, RECOMP_INPUT_PAD_SOURCE_RS,
    RECOMP_INPUT_PAD_SOURCE_UP, RECOMP_INPUT_PAD_SOURCE_DOWN, RECOMP_INPUT_PAD_SOURCE_LEFT, RECOMP_INPUT_PAD_SOURCE_RIGHT,
    RECOMP_INPUT_PAD_SOURCE_MISC, RECOMP_INPUT_PAD_SOURCE_P1, RECOMP_INPUT_PAD_SOURCE_P2, RECOMP_INPUT_PAD_SOURCE_P3,
    RECOMP_INPUT_PAD_SOURCE_P4, RECOMP_INPUT_PAD_SOURCE_TOUCHPAD, RECOMP_INPUT_PAD_SOURCE_COUNT
};

typedef enum RecompInputPadFamily {
    RECOMP_INPUT_PAD_FAMILY_XBOX = 0,
    RECOMP_INPUT_PAD_FAMILY_PS3 = 3,
    RECOMP_INPUT_PAD_FAMILY_PS4 = 4,
    RECOMP_INPUT_PAD_FAMILY_PS5 = 5,
} RecompInputPadFamily;

/* Per-port transition state for fight-scoped pad rebinds: suppresses physical
   sources whose binding changed across a menu <-> fight switch until released. */
typedef struct RecompInputPadTransition {
    bool initialized;
    bool rebind_active;
    uint32_t masked_sources;
} RecompInputPadTransition;

/* Display label for a source under the given pad family (PlayStation names its
   own face, shoulder, trigger, stick and start/back buttons). */
const char *recomp_input_bindings_source_label(RecompInputPadFamily family, bool pad, int source);

/* Built-in default host pad source for a binding, or -1 if out of range. */
int recomp_input_bindings_default_pad_source(unsigned binding);

/* Applies pad bindings (custom per-model/shared when rebind_active, default
   1:1 Xbox otherwise) to sampled host source values and writes into gamepad. */
void recomp_input_bindings_apply_pad(
    RecompInputPadTransition *state,
    const char *pad_id,
    bool rebind_active,
    const uint8_t source_values[RECOMP_INPUT_PAD_SOURCE_COUNT],
    RecompInputGamepad *gamepad);

/* Applies keyboard bindings using is_pressed(vk) and writes into gamepad;
   outside fights A and B come from the menu keys instead. A key held when
   that changes, whose meaning changes with it, presses nothing until
   released, so a fight's last press never lands on a menu. */
void recomp_input_bindings_apply_keyboard(
    bool (*is_pressed)(int key),
    bool in_fight,
    RecompInputGamepad *gamepad);

/* True if the given virtual-key code is currently assigned to any keyboard binding or menu key. */
bool recomp_input_bindings_key_bound(int vk);

#ifdef __cplusplus
}
#endif

#endif
