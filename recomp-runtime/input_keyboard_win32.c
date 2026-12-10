/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "input_keyboard_win32.h"

#include <string.h>

/* The presenter receives events on its worker; the guest samples elsewhere. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static SRWLOCK lock = SRWLOCK_INIT;
#else
#include <pthread.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#define AcquireSRWLockExclusive pthread_mutex_lock
#define ReleaseSRWLockExclusive pthread_mutex_unlock
#endif
static uint8_t held[RECOMP_INPUT_KEY_COUNT], pending[RECOMP_INPUT_KEY_COUNT], sampled[RECOMP_INPUT_KEY_COUNT];
static uint8_t hotkey_pending[RECOMP_INPUT_KEY_COUNT];
static uint8_t swallow[RECOMP_INPUT_KEY_COUNT];
static uint32_t generation;
static uint32_t text_exit_generation;
static char text[64];
static size_t text_size;
static bool text_wanted;

void recomp_input_keyboard_event(uint32_t key, bool down)
{
    if (key >= RECOMP_INPUT_KEY_COUNT) return;
    AcquireSRWLockExclusive(&lock);
    if (!down) swallow[key] = 0u;
    if (down && !held[key]) {
        pending[key] = 1u;
        hotkey_pending[key] = 1u;
    }
    held[key] = (uint8_t)down;
    ++generation;
    ReleaseSRWLockExclusive(&lock);
}

void recomp_input_keyboard_reset(void)
{
    AcquireSRWLockExclusive(&lock);
    memset(held, 0, sizeof held);
    memset(pending, 0, sizeof pending);
    memset(hotkey_pending, 0, sizeof hotkey_pending);
    memset(sampled, 0, sizeof sampled);
    memset(swallow, 0, sizeof swallow);
    text_size = 0u;
    ++generation;
    ReleaseSRWLockExclusive(&lock);
}

void recomp_input_keyboard_sample(uint8_t keys[RECOMP_INPUT_KEY_COUNT])
{
    AcquireSRWLockExclusive(&lock);
    for (uint32_t i = 0; i < RECOMP_INPUT_KEY_COUNT; ++i) {
        const uint8_t raw = held[i] | pending[i];
        sampled[i] = raw;
        keys[i] = (text_wanted || swallow[i]) ? 0u : raw;
        pending[i] = 0u;
    }
    ReleaseSRWLockExclusive(&lock);
}

uint32_t recomp_input_keyboard_generation(void)
{
    AcquireSRWLockExclusive(&lock);
    const uint32_t current = generation;
    ReleaseSRWLockExclusive(&lock);
    return current;
}

uint32_t recomp_input_keyboard_text_exit_generation(void)
{
    AcquireSRWLockExclusive(&lock);
    const uint32_t current = text_exit_generation;
    ReleaseSRWLockExclusive(&lock);
    return current;
}

bool recomp_input_keyboard_sampled(uint32_t key)
{
    if (key >= RECOMP_INPUT_KEY_COUNT) return false;
    AcquireSRWLockExclusive(&lock);
    const bool down = sampled[key] != 0u;
    ReleaseSRWLockExclusive(&lock);
    return down;
}

bool recomp_input_keyboard_poll_key(uint32_t key)
{
    if (key >= RECOMP_INPUT_KEY_COUNT) return false;
    AcquireSRWLockExclusive(&lock);
    const bool down = (held[key] | hotkey_pending[key]) != 0u;
    hotkey_pending[key] = 0u;
    ReleaseSRWLockExclusive(&lock);
    return down;
}

void recomp_input_keyboard_char(uint32_t character)
{
    if (character >= 0x80u) return;
    AcquireSRWLockExclusive(&lock);
    if (text_size < sizeof text) text[text_size++] = (char)character;
    ReleaseSRWLockExclusive(&lock);
}

size_t recomp_input_keyboard_take_text(char *out, size_t capacity)
{
    AcquireSRWLockExclusive(&lock);
    const size_t size = text_size < capacity ? text_size : capacity;
    memcpy(out, text, size);
    text_size = 0u;
    ReleaseSRWLockExclusive(&lock);
    return size;
}

void recomp_input_keyboard_want_text(bool wanted)
{
    AcquireSRWLockExclusive(&lock);
    if (text_wanted != wanted) {
        if (text_wanted && !wanted) {
            memcpy(swallow, held, sizeof swallow);
            memset(pending, 0, sizeof pending);
            memset(hotkey_pending, 0, sizeof hotkey_pending);
            ++text_exit_generation;
        }
        text_wanted = wanted;
        ++generation;
    }
    ReleaseSRWLockExclusive(&lock);
}

bool recomp_input_keyboard_text_wanted(void)
{
    AcquireSRWLockExclusive(&lock);
    const bool wanted = text_wanted;
    ReleaseSRWLockExclusive(&lock);
    return wanted;
}
