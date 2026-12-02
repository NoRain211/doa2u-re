/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_COMBO_HUD_H
#define DOA2U_RECOMP_COMBO_HUD_H

#include "runtime.h"
#include "game_hud_text.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fight HUD additions outside Sparring: the combo's damage under the game's
   own "N HIT COMBO !", Sparring's critical-stun segment over the life bars,
   and PC Settings' life bar colour. PC Settings' Frame Data row adds a panel
   in Sparring and over a Live fight with each side's last move: its own startup, active and recovery
   frames and the frame advantage on hit or on guard, measured from the game's motion
   and hit state, never a table. A hit that throws, launches or knocks the
   defender down, or puts it in a critical stun, has no advantage to measure
   (Free Step Dodge's frame data gives KND and Cr there), and shows that. */

/* The life bar colours PC Settings offers, in its row's order: the game's own,
   16 to pick from, and Custom, launcher.json's lifeBarCustom (RRGGBB). */
enum {
    RECOMP_LIFE_BAR_DEFAULT = 0,
    RECOMP_LIFE_BAR_CUSTOM = 17,
    RECOMP_LIFE_BAR_COLOURS = 18,
};
/* launcher.json's names for them. */
static const char *const RECOMP_LIFE_BAR_NAMES[RECOMP_LIFE_BAR_COLOURS] = {
    "default", "red", "orange", "gold", "yellow", "lime", "green", "teal", "cyan",
    "sky", "blue", "indigo", "purple", "magenta", "pink", "white", "silver", "custom",
};
/* Their colours, 0xRRGGBB; 0 for Default and Custom. */
static const uint32_t RECOMP_LIFE_BAR_RGB[RECOMP_LIFE_BAR_COLOURS] = {
    0u, 0xff2a2au, 0xff8a1eu, 0xffc21eu, 0xfff23au, 0xa6ff2eu, 0x2ee05au, 0x1ec8aau, 0x2ee6ffu,
    0x6ab8ffu, 0x2e62ffu, 0x6a3cf0u, 0xa64cffu, 0xff3cf0u, 0xff7ac8u, 0xffffffu, 0xb4b8c8u, 0u,
};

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

/* ---- Frame data ------------------------------------------------------- */

/* The last move measured for a side. Startup, active and recovery are the
   game's own frames from its per-move record (character data section 0x14).
   `outcome` is the last contact of that move: a hit, a guard, or a hit that
   knocked the defender down (KNOCKDOWN) or put it in a critical stun
   (CRITICAL), which have no advantage. `advantage` is the defender's
   remaining stun less the attacker's remaining recovery: positive is the
   attacker's. The outcome is cleared when the side's next move starts. */
typedef struct RecompFrameDataMove {
    bool valid;
    uint16_t move;          /* the game's own move id (0x87ae62) */
    uint16_t startup;
    uint16_t active;
    uint16_t recovery;
    enum {
        RECOMP_FRAME_DATA_NONE = 0, RECOMP_FRAME_DATA_HIT = 1, RECOMP_FRAME_DATA_GUARD = 2,
        RECOMP_FRAME_DATA_KNOCKDOWN = 3, RECOMP_FRAME_DATA_CRITICAL = 4
    } outcome;
    int advantage;
} RecompFrameDataMove;

/* One side's panel row: the move's frames, then the one result that applies.
   The outcome label is empty until the move connects. `value` is its number
   (or KND, Cr), drawn in `tone`: the game's blue for plus, red for minus, the
   info bar's value colour for zero and for a knockdown or critical stun. */
typedef struct RecompFrameDataText {
    char frames[96];        /* "P1  Startup 14  Active 2  Recovery 25" */
    char outcome[16];       /* "On Hit" or "On Guard"; empty when none */
    char value[8];          /* "+9", "-8", "0", "KND" or "Cr"; empty when none */
    RecompHudTextTone tone;
} RecompFrameDataText;

/* One frame of the fight state the frame data follows. The runner's hooks
   fill it from guest memory; tests fill it by hand. */
typedef struct RecompFrameDataSample {
    uint16_t move[2];       /* 0x87ae62 + 0x94 side: the move id */
    uint8_t state[2];       /* 0x87ae67 + 0x94 side: the motion class */
    uint8_t connected[2];   /* 0x87ae86 + 0x94 side: a hitbox connected */
    uint8_t critical[2];    /* 0xdf38c0 + side: in a critical stun */
    uint8_t started[2];     /* fighter_move_start ran for this side this frame */
    uint16_t damage[2];     /* 0x87ae56 + 0x94 side: the side's hit damage */
    uint16_t record[2][3];  /* section 0x14 per move: startup, active, recovery */
} RecompFrameDataSample;

/* PC Settings' Frame Data row: the panel in Sparring and over a Live fight. */
void recomp_combo_hud_set_frame_data(bool on);
/* Logged on to DOA ONLINE, where Sparring cannot start: the panel shows only
   over a Live fight on rollback (live_session.h). */
void recomp_combo_hud_set_frame_data_online(bool online);
/* The panel's tracking state, which the rollback ring saves and restores with
   the fight so a frame run again counts once (synctest_modules.c). */
size_t recomp_combo_hud_frame_state_size(void);
void recomp_combo_hud_frame_state_save(void *saved);
void recomp_combo_hud_frame_state_restore(const void *saved);
const RecompFrameDataMove *recomp_combo_hud_frame_data(unsigned side);
/* One side's panel text, drawn in the game's lettering (game_hud_text.h). */
void recomp_combo_hud_frame_data_text(unsigned side, RecompFrameDataText *text);
/* Adds one frame: what the move-start hook and a hit pass, before and after
   the game's own processing, saw. The hit-pass hook calls this. */
void recomp_combo_hud_frame_sample(const RecompFrameDataSample *sample);
RecompFunction recomp_combo_hud_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
