/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_PLATFORM_RANDOM_H
#define DOA2U_RECOMP_PLATFORM_RANDOM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <errno.h>
#include <sys/random.h>
#endif

/* Fills out[0..size) with OS cryptographic random bytes. */
static inline bool recomp_platform_random_bytes(uint8_t *out, size_t size)
{
    if (size == 0u) return true;
    if (out == NULL) return false;
#ifdef _WIN32
    while (size > 0u) {
        const ULONG chunk = size > 0xffffffffu ? 0xffffffffu : (ULONG)size;
        if (BCryptGenRandom(NULL, out, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        out += chunk;
        size -= chunk;
    }
    return true;
#elif defined(__APPLE__)
    arc4random_buf(out, size);
    return true;
#else
    size_t got = 0u;
    while (got < size) {
        const ssize_t count = getrandom(out + got, size - got, 0);
        if (count < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (count == 0) return false;
        got += (size_t)count;
    }
    return true;
#endif
}

#endif
