/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "controller_names.h"
#include "utf8_text.h"

#include <string.h>

enum { MIN_WORD = 8 }; /* the fewest characters a cut at a space keeps */

bool recomp_controller_name(const char *name, char out[RECOMP_CONTROLLER_NAME_MAX + 1])
{
    char clean[RECOMP_CONTROLLER_NAME_MAX + 1];
    size_t length = 0u;
    bool space = false, more = false;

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
        clean[length++] = c < 0x7fu ? (char)c : '?';
    }
    if (more) {
        /* Room for the dots; cut between words unless that leaves a stub. */
        size_t keep = RECOMP_CONTROLLER_NAME_MAX - 3u;
        size_t word = keep;
        while (word >= MIN_WORD && clean[word] != ' ') --word;
        if (word >= MIN_WORD) keep = word;
        memcpy(clean + keep, "...", 3u);
        length = keep + 3u;
    }
    /* The kept text, dots aside, must show a letter or digit. */
    bool letters = false;
    for (size_t i = 0u; i < length - (more ? 3u : 0u) && !letters; ++i) {
        const char c = clean[i];
        letters = (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z');
    }
    if (!letters) return false;
    memcpy(out, clean, length);
    out[length] = '\0';
    return true;
}
