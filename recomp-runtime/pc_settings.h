/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_PC_SETTINGS_H
#define DOA2U_RECOMP_PC_SETTINGS_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PC SETTINGS: a page of the game's Options menu, drawn by the game's own
   option pages, that the main menu's PC SETTINGS entry (menu_quit.c) opens
   alone. The rows are the launcher's settings; their choices are indexes
   into these lists. */
enum RecompPcSetting {
    RECOMP_PC_RESOLUTION,    /* 480p, 720p, 1080p, 1440p, 4K */
    RECOMP_PC_MSAA,          /* Off, 2x, 4x, 8x */
    RECOMP_PC_SMAA,          /* Off, On */
    RECOMP_PC_SHARPEN,       /* Off, Low, Medium, High */
    RECOMP_PC_AO,            /* Off, On */
    RECOMP_PC_LIGHTING,      /* Original, Per-pixel */
    RECOMP_PC_SCREEN,        /* 4:3, 16:9, 16:10, 21:9, 32:9 */
    RECOMP_PC_RENDERER,      /* Direct3D 11, Vulkan, Direct3D 12 */
    RECOMP_PC_VRR,           /* Off, On */
    RECOMP_PC_AUDIO,         /* Stereo, 5.1 Surround */
    RECOMP_PC_INTRO,         /* Play, Skip */
    RECOMP_PC_UNLOCKS,       /* Everything, Earn */
    RECOMP_PC_CPU_COSTUMES,  /* Default, Random */
    RECOMP_PC_FREE_CAMERA,   /* Off, On */
    RECOMP_PC_DEDICATION,    /* Show, Hide */
    RECOMP_PC_LIFE_BAR,      /* Default, 16 colours, Custom (combo_hud.h) */
    RECOMP_PC_FIGHT_HUD,     /* Original, Damage, Stun Meter, Both (combo_hud.h) */
    RECOMP_PC_HIT_VOICES,    /* Off, Quiet, Normal, Loud (hit_voice.h) */
    RECOMP_PC_KO_REPLAY,     /* Original, Dynamic (ko_replay.h) */
    RECOMP_PC_DISPLAY_MODE,  /* Windowed, Borderless, Fullscreen (exclusive) */
    RECOMP_PC_MUSIC_VOLUME,  /* 0-100: the game's own Options > Sound volumes (pc_settings.c) */
    RECOMP_PC_EFFECTS_VOLUME, /* the game's S.E. Volume */
    RECOMP_PC_VOICE_VOLUME,
    RECOMP_PC_NETPLAY_STATS, /* Off, On: a rollback fight's corner readout (netplay_stats.h) */
    RECOMP_PC_FRAME_DATA,    /* Off, Sparring, Always (RecompPcHudScope, frame_data.h) */
    RECOMP_PC_HOLD_FEEDBACK, /* Off, Sparring, Always (RecompPcHudScope, hold_feedback.h) */
    RECOMP_PC_JUKEBOX_TOAST, /* Off, On: name a Jukebox track as it starts (jukebox_toast.h) */
    RECOMP_PC_NETPLAY_DELAY, /* Auto, 0-8 F: rollback input delay override */
    RECOMP_PC_REMEMBER_PICKS, /* Off, On: start Character and Stage Select on the last picks (select_memory.h) */
    RECOMP_PC_KEYBOARD_PORT, /* P1, P2, P3, P4: which player port the keyboard drives */
    RECOMP_PC_FPS,           /* 60, 120, 180, 240: native frame interpolation (d3d_interp.h) */
    RECOMP_PC_VOICE_CHAT,    /* Muted, On, Off: Live voice chat and the microphone (voice_capture.h) */
    RECOMP_PC_SETTING_COUNT
};

/* Frame Data and Hold Feedback's choices: Sparring only, or Sparring and a
   Live fight on rollback. */
enum RecompPcHudScope {
    RECOMP_PC_HUD_OFF = 0,
    RECOMP_PC_HUD_SPARRING = 1,
    RECOMP_PC_HUD_ALWAYS = 2,
    RECOMP_PC_HUD_SCOPES = 3
};

/* The launcher's values behind the Resolution, MSAA, Sharpening, Screen and
   Frame Rate choices, in the rows' order. 21:9 (NULL) saves the monitor's own
   shape. Sharpening is AMD FidelityFX CAS sharpness, 0 being off. */
static const uint16_t RECOMP_PC_HEIGHTS[] = {480u, 720u, 1080u, 1440u, 2160u};
static const uint8_t RECOMP_PC_SAMPLES[] = {1u, 2u, 4u, 8u};
static const float RECOMP_PC_SHARPNESS[] = {0.0f, 0.3f, 0.6f, 1.0f};
static const char *const RECOMP_PC_SCREENS[] = {"4:3", "16:9", "16:10", NULL, "32:9"};
static const uint16_t RECOMP_PC_FPS_VALUES[] = {60u, 120u, 180u, 240u};
enum { RECOMP_PC_FPS_COUNT = sizeof RECOMP_PC_FPS_VALUES / sizeof RECOMP_PC_FPS_VALUES[0] };
/* The Frame Rate choice saving exactly fps; any other value is 60 fps (choice 0). */
static inline uint8_t recomp_pc_fps_choice(long fps)
{
    for (uint8_t choice = 0u; choice < RECOMP_PC_FPS_COUNT; ++choice)
        if (RECOMP_PC_FPS_VALUES[choice] == fps) return choice;
    return 0u;
}
static inline uint16_t recomp_pc_fps_value(unsigned choice)
{
    return RECOMP_PC_FPS_VALUES[choice % RECOMP_PC_FPS_COUNT];
}
enum { RECOMP_PC_ULTRAWIDE = 3 };

/* The number of choices a setting has. */
unsigned recomp_pc_settings_choices(unsigned setting);
/* True when a change takes effect at once; the others apply at the next launch.
   Unlocks, CPU costumes and the free camera do unless the host turns them off;
   the host marks others its renderer applies live, after recomp_pc_settings_install. */
bool recomp_pc_settings_applies_now(unsigned setting);
void recomp_pc_settings_set_live(unsigned setting, bool live);
/* A row that is not live applies when the player leaves DOA ONLINE, not at the next launch. */
void recomp_pc_settings_set_after_online(unsigned setting, bool on);

typedef struct RecompPcSettingsHost {
    /* A choice the player changed; the host applies it if it applies now. */
    void (*changed)(unsigned setting, unsigned choice, void *context);
    /* The page closed: the host saves the choices. */
    void (*closed)(void *context);
    void *context;
    /* QUICK SETTINGS' pause-menu visuals (fight_menu.c): a row plate, the
       header, a row's text and the bottom description. NULL leaves the page
       undrawn, as model tests do. */
    void (*draw_plate)(int x, int y, int width, bool selected);
    void (*draw_title)(int x, int y, int width, uint32_t text);
    void (*draw_text)(uint32_t text, int x, int y, bool bright, unsigned align); /* 0 left, 1 centre, 2 right */
    void (*draw_description)(uint32_t text);
    /* QUICK SETTINGS' input: the pause menu's buttons pressed this frame on
       the pausing player's pad (hold-repeat included), and a game sound by id.
       NULL buttons leaves the page without input. */
    uint32_t (*buttons)(void);
    void (*sound)(unsigned id);
    /* The host's name for the controller on a player port, or NULL for none;
       the Controllers category shows it. Read as the page draws. */
    const char *(*pad_name)(unsigned port, void *context);
} RecompPcSettingsHost;

/* Call at each boot, after the XBE is loaded and before the game runs: puts
   the page, its text and the current choices in the runner's guest asset
   area. */
void recomp_pc_settings_install(const RecompPcSettingsHost *host,
    const uint8_t choices[RECOMP_PC_SETTING_COUNT]);
uint8_t recomp_pc_settings_choice(unsigned setting);
/* The main menu's PC SETTINGS entry: Options, entered next, opens the page alone. */
void recomp_pc_settings_request_page(void);
/* QUICK SETTINGS (fight_menu.h): the same page over a paused fight, driven by
   the pause menu's own pad (the host's buttons). open false when the page has no choices yet.
   Back goes out a level (rows to categories, then closes); draw shows it. */
bool recomp_pc_settings_quick_open(void);
void recomp_pc_settings_quick_input(void);
void recomp_pc_settings_quick_draw(void);
bool recomp_pc_settings_quick_active(void);
void recomp_pc_settings_quick_close(void);
RecompFunction recomp_pc_settings_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
