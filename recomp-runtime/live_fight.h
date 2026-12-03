/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_FIGHT_H
#define DOA2U_RECOMP_LIVE_FIGHT_H

/* The game's own Xbox Live lockstep, replaced while a Live fight runs on
   rollback (netplay_session.cpp, RollbackMode::Live). A manual lookup
   (live_xapi.c, program_manual.c) asks for the guest addresses here before
   the program's own body; outside Live every address keeps its body. */
#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NULL for every address unless a rollback session is enabled this boot
   (Live lockstep hooks require Live; audited hidden-draw skip hooks also
   register for Loopback). Every hook forwards to the game's own body when
   its session or hidden-draw skip is inactive. */
RecompFunction recomp_live_fight_lookup(uint32_t guest_address);

/* netplay_session.cpp: Live / rollback session state for this boot. Declared
   here because live_fight.c is C and netplay_session.h is C++. */
bool recomp_netplay_session_live(void);
bool recomp_netplay_session_enabled(void);

#ifdef __cplusplus
}
#endif

#endif
