/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_CONTROLLER_NAMES_H
#define DOA2U_RECOMP_CONTROLLER_NAMES_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The most characters a controller's name shows: what fits PC SETTINGS' value column. */
enum { RECOMP_CONTROLLER_NAME_MAX = 26 };

/* A host controller's name as the game's font can draw it: whitespace runs
   (control characters, DEL and no-break spaces count as whitespace) become
   one space, any other character past ASCII becomes '?', and a
   name past RECOMP_CONTROLLER_NAME_MAX characters is cut with "...". out takes
   RECOMP_CONTROLLER_NAME_MAX + 1 bytes. False, leaving out empty, when the
   name is missing or has no letter or digit left to show. */
bool recomp_controller_name(const char *name, char out[RECOMP_CONTROLLER_NAME_MAX + 1]);

#ifdef __cplusplus
}
#endif

#endif
