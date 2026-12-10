/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_DSOUND_EFFECTS_ADAPTER_H
#define DOA2U_RECOMP_DSOUND_EFFECTS_ADAPTER_H
#include "runtime.h"
RecompFunction recomp_dsound_effects_lookup_manual(uint32_t address);
size_t recomp_dsound_effects_state_size(void);
void recomp_dsound_effects_state_save(void *state);
void recomp_dsound_effects_state_restore(const void *state);
bool recomp_dsound_effects_state_equal(const void *left, const void *right, size_t size);
/* False when the effects image was replaced/released, or an uncaptured image
   was mutated since the save. */
bool recomp_dsound_effects_state_restorable(const void *state);
void recomp_dsound_effects_reset(void);
uint32_t recomp_dsound_effects_headroom(uint32_t bin);
/* Listener position then velocity, as last set (committed or deferred). */
void recomp_dsound_listener_vectors(float vectors[6]);
#endif
