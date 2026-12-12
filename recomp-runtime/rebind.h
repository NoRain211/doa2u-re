/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_REBIND_H
#define DOA2U_RECOMP_REBIND_H

#include "input_model.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What REBIND in the game's Button Config screen (pc_settings.c) changes:
   the key or host pad button behind each pad button (input_host_win32.h).
   The screen runs on the game's thread; the changes happen where pads are
   sampled, in recomp_rebind_filter. A device is 0 for the keyboard, 1 to 4
   for the controller on that port, whose model's own set it changes, or
   RECOMP_REBIND_ALL for the shared set. */

/* The device that stands for every controller: the shared set. */
#define RECOMP_REBIND_ALL (RECOMP_INPUT_PORT_COUNT + 1u)
/* The keyboard's menu keys follow its bindings: binding RECOMP_REBIND_MENU +
   RECOMP_INPUT_MENU_CONFIRM or _CANCEL, on device 0 only. */
#define RECOMP_REBIND_MENU RECOMP_INPUT_BIND_COUNT

/* The next fresh press on the keyboard (device 0), on that port's pad or, for
   RECOMP_REBIND_ALL, on any pad goes to binding; a press on the other kind of
   device cancels. */
void recomp_rebind_listen(unsigned binding, unsigned device);
bool recomp_rebind_listening(void);
/* Gives every binding of the keyboard (and its menu keys), or of the shared set, its default, or
   drops the controller model's own set so its pads use the shared one. */
void recomp_rebind_reset(unsigned device);
/* The name of what presses a binding, as the JSON files spell it; NULL for
   nothing, or for a device with no pad. */
const char *recomp_rebind_name(unsigned binding, unsigned device);
/* The same source as the screens show it: a PlayStation pad's own button
   names in place of the Xbox ones; NULL as recomp_rebind_name gives it. */
const char *recomp_rebind_label(unsigned binding, unsigned device);
/* The files RECOMP_KEYBOARD_SETTINGS and RECOMP_CONTROLLER_SETTINGS name
   hold each button's key or pad button, such as {"a": "Space", "y": ""}
   ("" for nothing); a button left out keeps its default. The controller file
   also holds the shared set for pads of a model with none of its own, and
   under "controllers" a set for each model, keyed by its identity
   (input_host_win32.h): {"045e:028e": {"a": "B"}}, whose missing buttons
   come from the shared set. The keyboard file also holds its menu keys,
   "confirm" and "cancel"; a file without them gives them the keys it gives
   "a" and "b", so the menus keep working as before menu keys were kept. Load reads them before pads are sampled,
   reporting what it cannot use; save writes them back if anything changed. */
void recomp_rebind_load(void);
void recomp_rebind_save(void);
/* Sees each sampled pad first: while it listens, and after a change until
   every button is up, the game gets an idle pad. */
void recomp_rebind_filter(uint32_t port, RecompInputGamepad *pad);
/* A pad that was not sampled is not holding a button: settling ends even if
   the pad was unplugged while one was down. */
void recomp_rebind_release(uint32_t port);

#ifdef __cplusplus
}
#endif

#endif
