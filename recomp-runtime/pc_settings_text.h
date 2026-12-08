/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_PC_SETTINGS_TEXT_H
#define DOA2U_RECOMP_PC_SETTINGS_TEXT_H

#include "pc_settings.h"
#include "runner_assets.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RECOMP_PC_CATEGORIES = 6,
    RECOMP_PC_MAX_CHOICES = 18,
};

typedef struct RecompPcLanguage {
    const recomp_utf16 *rows[RECOMP_PC_SETTING_COUNT];
    const recomp_utf16 *values[RECOMP_PC_SETTING_COUNT][RECOMP_PC_MAX_CHOICES];
    const recomp_utf16 *timing[2]; /* after a setting's help unless it applies at once: next launch, after DOA ONLINE */
    const recomp_utf16 *categories[RECOMP_PC_CATEGORIES];
    const recomp_utf16 *category_help[RECOMP_PC_CATEGORIES];
    const recomp_utf16 *devices[3]; /* what a controller row shows: Keyboard, None, Controller */
    const recomp_utf16 *row_help[RECOMP_PC_SETTING_COUNT]; /* what each setting does */
    const recomp_utf16 *life_bar_custom_help; /* Life Bar on Custom */
    const recomp_utf16 *port_help; /* a controller row */
} RecompPcLanguage;

/* The game's language (0x212e0): Japanese, English, French, German, Italian, Spanish.
   Japanese reads English. */
const RecompPcLanguage *recomp_pc_settings_language(unsigned language);

#ifdef __cplusplus
}
#endif

#endif
