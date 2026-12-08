/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_BUTTON_CONFIG_H
#define DOA2U_RECOMP_BUTTON_CONFIG_H

#include "kernel_abi.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Button Config: the Controller page's Rebind row, and the game's Button
   Config screen (scene 0x19) while it rebinds. pc_settings.c owns PC SETTINGS
   and calls these from the Options menu hooks both pages share. */

/* What the screen changes (rebind.h): what presses a binding (NULL for
   nothing), listening for a new key or pad button, giving the keyboard or the
   shared set its defaults, and the screen closing, when the host saves. A
   device is 0 for the keyboard, 1 to 4 for the controller on that port (its
   name from pad_name, NULL for no pad), or RECOMP_REBIND_ALL for the shared
   set. Reset on a controller drops its model's own set. */
typedef struct RecompButtonConfigHost {
    const char *(*bound)(unsigned binding, unsigned device);
    /* The same source as the screen shows it: "Cross" on a PlayStation pad,
       "A" and the settings files' names everywhere else. */
    const char *(*label)(unsigned binding, unsigned device);
    void (*listen)(unsigned binding, unsigned device);
    bool (*listening)(void);
    void (*reset)(unsigned device);
    void (*closed)(void);
    /* The name of the pad on a 0-based port (device - 1), or NULL for no pad. */
    const char *(*pad_name)(unsigned port);
    /* The 0-based player port the keyboard drives, or NULL to use the active menu slot. */
    uint32_t (*keyboard_port)(void);
    /* The active menu pad's confirm button ("Cross" on PlayStation, "A" on
       Xbox), or NULL to keep "A". Menus stay on default pad buttons while
       controller rebinds apply only in fights. */
    const char *(*confirm_label)(void);
} RecompButtonConfigHost;

/* Without it the Rebind row does nothing. */
void recomp_button_config_install(const RecompButtonConfigHost *host);
RecompFunction recomp_button_config_lookup_manual(uint32_t guest_address);

/* True when it handled the call, so the caller leaves it to the game. */
bool recomp_button_config_input(void);          /* Options update: the Rebind row */
/* Opens the Button Config rebind screen from PC SETTINGS -> Controllers,
   returning there when closed. False when no host is installed. */
bool recomp_button_config_open_from_pc(void);
bool recomp_button_config_rows(uint16_t page, uint32_t *rows);
bool recomp_button_config_text(void);           /* 0x910a0: the Rebind row's label */
/* The help line's text id, or 0 for the game's; may rewrite args. */
unsigned recomp_button_config_help(uint16_t page, uint16_t row, uint32_t args[3]);
/* The page's layout, or 0 for the game's. */
uint32_t recomp_button_config_layout(uint16_t page);
/* The rebinding layout where the game's page 4 one is passed, or 0. */
uint32_t recomp_button_config_cursor(uint32_t template_address);

#ifdef __cplusplus
}
#endif

#endif
