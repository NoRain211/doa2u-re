/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_INPUT_KEYBOARD_WIN32_H
#define DOA2U_INPUT_KEYBOARD_WIN32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { RECOMP_INPUT_KEY_COUNT = 256u };

void recomp_input_keyboard_event(uint32_t key, bool down);
void recomp_input_keyboard_reset(void);
/* Consume press edges while preserving keys still held by the window. Keys
   pressed while text capture is active, or still held when it ends, read as
   zero here until released, while sampled() keeps the raw window state. */
void recomp_input_keyboard_sample(uint8_t keys[RECOMP_INPUT_KEY_COUNT]);
/* Incremented on every key event, reset or text-capture state change. */
uint32_t recomp_input_keyboard_generation(void);
/* Incremented each time text capture ends, so held host keys stay swallowed. */
uint32_t recomp_input_keyboard_text_exit_generation(void);
/* Whether the last sample saw the key, to tell its pad alias from a pad's button. */
bool recomp_input_keyboard_sampled(uint32_t key);
/* Poll a host hotkey (held or pressed since the last poll) independently of
   pad sampling, so chat/voice keys work on any controller port. */
bool recomp_input_keyboard_poll_key(uint32_t key);
/* Typed ASCII characters, including Enter, Backspace and Esc, from WM_CHAR.
   Up to 64 wait and later ones are dropped. take copies up to capacity of
   them, discards the rest and returns the count; out is not NUL-terminated. */
void recomp_input_keyboard_char(uint32_t character);
size_t recomp_input_keyboard_take_text(char *out, size_t capacity);
/* Whether a text box is open. The SDL window turns on text input only then,
   as that can show the Steam Deck's on-screen keyboard; Windows ignores it. */
void recomp_input_keyboard_want_text(bool wanted);
bool recomp_input_keyboard_text_wanted(void);

#ifdef __cplusplus
}
#endif
#endif
