/* SPDX-License-Identifier: GPL-3.0-or-later */
/* C-callable core interfaces for game_render_state.c (0x286790-0x287000).
   Decompiled callers pass arguments as C parameters instead of marshaling a
   guest x86 frame; lifted callers enter through the thin ABI thunks
   registered in recomp_render_state_lookup_manual(). The cores still call
   guest SDK functions, which push their frames below the current guest ESP,
   and game_render_bind_material clobbers guest ECX/EDX for the register-ABI
   SetRenderState call. */
#ifndef RECOMP_GAME_RENDER_STATE_H
#define RECOMP_GAME_RENDER_STATE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0x00286790: true when the bounding sphere {x, y, z, radius} at
   sphere_address intersects the camera's view cone. */
bool game_render_sphere_in_view_cone(uint32_t sphere_address);

/* 0x00286c00: binds a material record and updates dirty render-state shadows.
   When spec_spill_slot is non-zero, writes the pre-fade specular power there
   to preserve the original x86 argument-slot spill for lifted callers. */
void game_render_bind_material(uint32_t material_address, uint32_t spec_spill_slot);

/* 0x00286d30: binds `stage_count` material stage descriptors at
   descriptor_address and disables remaining stages up to 4. When
   mip_spill_slot is non-zero, mirrors the original x86 mip-bias spill there. */
void game_render_bind_material_stages(
    uint32_t descriptor_address, int32_t stage_count, uint32_t mip_spill_slot);

/* 0x00287000: binds streams/indices if the chunk's binding id changed, then
   submits its indexed triangle draw. */
void game_render_draw_mesh_chunk(uint32_t chunk_address);

#ifdef __cplusplus
}
#endif

#endif
