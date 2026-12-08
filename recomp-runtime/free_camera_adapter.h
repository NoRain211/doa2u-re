/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_FREE_CAMERA_ADAPTER_H
#define DOA2U_RECOMP_FREE_CAMERA_ADAPTER_H

#include "runtime.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* With RECOMP_FREE_CAMERA=1, hooks the input samples and the fiber switches
   for the free camera and the scene freeze; returns false when it is off.
   Online (logged on to DOA ONLINE, or a synctest) removes the hooks. */
bool recomp_free_camera_install(bool online);
/* PC Settings: turns the free camera on or off while the game runs. */
void recomp_free_camera_set_enabled(bool on);
/* DOA ONLINE's logon state: online removes the hooks and gives the camera
   back; leaving restores them for the player's setting. */
void recomp_free_camera_set_online(bool online);
bool recomp_free_camera_enabled(void);
/* The camera can fly this run: allowed, installed and offline. */
bool recomp_free_camera_available(void);
/* True while the free camera or photo mode currently holds the camera. */
bool recomp_free_camera_active(void);
/* Photo mode (fight_menu.c, the pause menu's PHOTO MODE, and F1 in a fight):
   the camera flies, the scene is frozen and the HUD is hidden, with a help
   strip the saved shot leaves out. Back (B) or Escape asks to leave, the next
   camera build leaves, and the pause menu comes up again when it came from it.
   port is the pad that drives it (the pausing player's; 0 for F1 or R3), with
   the keyboard. False when the camera cannot fly. */
bool recomp_free_camera_enter_photo(bool from_pause, uint32_t port);
bool recomp_free_camera_photo_active(void);
/* Called, from the camera build, after PHOTO MODE left to the pause menu. */
void recomp_free_camera_set_photo_exit(void (*hook)(void));
/* Re-applies the free camera's tighter near clip plane (0x00879C00) while
   flying; called from camera_setup (0x00034E10) after it resets it to 0.3. */
void recomp_free_camera_apply_near_plane(void);
/* The camera build (0x000399D0) and stage occlusion fades; each checks the
   setting and the online state. */
RecompFunction recomp_free_camera_lookup_manual(uint32_t guest_address);

#ifdef __cplusplus
}
#endif

#endif
