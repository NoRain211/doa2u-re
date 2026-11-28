/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "controller_names.h"
#include "utf8_text.h"

#include <string.h>

enum { MIN_WORD = 8 }; /* the fewest characters a cut at a space keeps */

bool recomp_controller_name(const char *name, char out[RECOMP_CONTROLLER_NAME_MAX + 1])
{
    char clean[RECOMP_CONTROLLER_NAME_MAX + 1];
    size_t length = 0u;
    bool letters = false, space = false, more = false;

    out[0] = '\0';
    while (name != NULL && *name != '\0' && !more) {
        const uint32_t c = recomp_utf8_next(&name);
        if (c <= ' ' || c == 0x7fu || c == 0xa0u) {
            space = length > 0u;
            continue;
        }
        if (length + (space ? 1u : 0u) >= RECOMP_CONTROLLER_NAME_MAX) {
            more = true;
            break;
        }
        if (space) clean[length++] = ' ';
        space = false;
        const bool ascii = c < 0x7fu;
        letters |= ascii && ((c >= '0' && c <= '9') || ((c | 0x20u) >= 'a' && (c | 0x20u) <= 'z'));
        clean[length++] = ascii ? (char)c : '?';
    }
    if (!letters) return false;
    if (more) {
        /* Room for the dots; cut between words unless that leaves a stub. */
        size_t keep = RECOMP_CONTROLLER_NAME_MAX - 3u;
        size_t word = keep;
        while (word >= MIN_WORD && clean[word] != ' ') --word;
        if (word >= MIN_WORD) keep = word;
        memcpy(clean + keep, "...", 3u);
        length = keep + 3u;
    }
    memcpy(out, clean, length);
    out[length] = '\0';
    return true;
}
