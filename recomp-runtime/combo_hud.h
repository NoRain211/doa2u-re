/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_COMBO_HUD_H
#define DOA2U_RECOMP_COMBO_HUD_H

#include "runtime.h"
#include "frame_data.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fight HUD additions outside Sparring: the combo's damage under the game's
   own "N HIT COMBO !", Sparring's critical-stun segment over the life bars,
   and PC Settings' life bar colour. Frame data (PC Settings' Frame Data row)
   lives in frame_data.h / frame_data.c and is re-exported here for callers. */

/* The life bar colours PC Settings offers, in its row's order: the game's own,
   16 to pick from, and Custom, launcher.json's lifeBarCustom (RRGGBB). */
enum {
    RECOMP_LIFE_BAR_DEFAULT = 0,
    RECOMP_LIFE_BAR_CUSTOM = 17,
    RECOMP_LIFE_BAR_COLOURS = 18,
};

/* One entry in PC Settings' life bar colour table: its launcher.json name and
   its 0xRRGGBB colour (0 for Default and Custom). */
typedef struct RecompLifeBarColour {
    const char *name;
    uint32_t rgb;
} RecompLifeBarColour;

/* Single source of truth for life bar names and RGB values. Kept as an inline
   accessor so there is no file-scope static array duplication or unused-variable
   warning, and targets like pc_settings_store_test can use it without linking
   combo_hud.c. */
static inline const RecompLifeBarColour *recomp_life_bar_colours(void)
{
    static const RecompLifeBarColour colours[RECOMP_LIFE_BAR_COLOURS] = {
        {"default", 0u},        {"red", 0xff2a2au},     {"orange", 0xff8a1eu},
        {"gold", 0xffc21eu},    {"yellow", 0xfff23au},  {"lime", 0xa6ff2eu},
        {"green", 0x2ee05au},   {"teal", 0x1ec8aau},    {"cyan", 0x2ee6ffu},
        {"sky", 0x6ab8ffu},     {"blue", 0x2e62ffu},    {"indigo", 0x6a3cf0u},
        {"purple", 0xa64cffu},  {"magenta", 0xff3cf0u}, {"pink", 0xff7ac8u},
        {"white", 0xffffffu},   {"silver", 0xb4b8c8u},  {"custom", 0u},
    };
    return colours;
}

/* Call at each boot. Each player's PC Settings decides the additions, online
   too: they change no fight state the Live check hashes and no guest timing. */
void recomp_combo_hud_install(void);
/* PC Settings' Combo HUD row: the damage line and the critical-stun segment
   (the Life Bar row keeps its colour either way). */
void recomp_combo_hud_set_enabled(bool on);
/* custom_rgb is 0xRRGGBB, used when colour is RECOMP_LIFE_BAR_CUSTOM. */
void recomp_combo_hud_set_life_bar_colour(unsigned colour, uint32_t custom_rgb);
/* PC Settings' Fight HUD: 0 Original (the base game's HUD), 1 the combo
   damage line only, 2 the critical-stun segment only, 3 both. */
enum { RECOMP_FIGHT_HUD_ORIGINAL = 0, RECOMP_FIGHT_HUD_DAMAGE = 1, RECOMP_FIGHT_HUD_STUN = 2, RECOMP_FIGHT_HUD_BOTH = 3 };
void recomp_combo_hud_set_choice(unsigned choice);

/* ---- Frame data (implemented in frame_data.c) ------------------------- */

void recomp_combo_hud_set_frame_data(bool on);
void recomp_combo_hud_set_frame_data_online(bool online);
size_t recomp_combo_hud_frame_state_size(void);
void recomp_combo_hud_frame_state_save(void *saved);
void recomp_combo_hud_frame_state_restore(const void *saved);
const RecompFrameDataMove *recomp_combo_hud_frame_data(unsigned side);
void recomp_combo_hud_frame_data_text(unsigned side, RecompFrameDataText *text);
void recomp_combo_hud_frame_sample(const RecompFrameDataSample *sample);
RecompFunction recomp_combo_hud_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
