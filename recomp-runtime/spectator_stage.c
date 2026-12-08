/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "spectator_stage.h"
#include "kernel_abi.h"

#include <stdbool.h>

/* An online spectator plays the fight from the game's type-16 stream. Each
   side's g_fighter_motion_event (0x87ae95, 0x94 per side) is a one-frame
   pulse that motion_script_step sets and fighter_hit_frame_process clears
   (0x107505); a spectator runs the first but not the second, so a 2 stays
   set, even across matches, as battle_side_reset (0xc3c60) stops at 0x87ae94.

   Stage 51 (stage51_update -> 0x1d35b0) saves the triggers 0x87ae95,
   0x87ae74, 0x87af29 and 0x87af08 in 0x1d28a0, which on a spectator
   (0xff930) overwrites them from the stream frame (0xff990). Between
   batches the stream has no frame for a frame or more, so 0x1d28a0 leaves
   the local values; a stale 2 then makes 0x1d0200 damage the wall again
   every few frames (sound 0x14b and four 0x14d, a large white flash). On
   those frames the triggers are cleared; 0x1d35b0 still puts the saved
   values back after the stage update. No other stage saves the triggers and
   overwrites them from the stream.

   Both hooks change only a spectator's memory: an online fighter (local
   slot 0 or 1) and offline play keep the game's own bodies. */
enum {
    MOTION_EVENT = 0x0087ae95u, /* g_fighter_motion_event, side 0 */
    SIDE_STRIDE = 0x94u,
};

static const uint32_t stage51_triggers[] = {0x0087ae95u, 0x0087ae74u, 0x0087af29u, 0x0087af08u};

extern void sub_000C3C60(void); /* battle_side_reset(side): cdecl, ret */
extern void sub_001D28A0(void); /* stage 51 stream exchange: EDI the stage, ret */
extern void sub_000FF930(void); /* nonzero while a spectator plays the stream */
extern void sub_000FF990(void); /* this frame of the stream, or NULL */
extern void sub_0029F790(void); /* online_session_active */
extern void sub_00298F70(void); /* online_get_local_player_slot: -1 for a spectator */

/* The extra guest calls run after the game's body returned; the caller sees
   that body's registers and flags. */
typedef struct Saved {
    RecompRegisters registers;
    uint32_t flags;
} Saved;

static Saved save(void) { return (Saved){recomp_runtime.registers, recomp_runtime.arithmetic_flags}; }

static void restore(Saved saved)
{
    recomp_runtime.registers = saved.registers;
    recomp_runtime.arithmetic_flags = saved.flags;
}

static void side_reset(void)
{
    const uint32_t side = *recomp_memory(recomp_runtime.registers.esp + 4u, 1u);
    sub_000C3C60();
    const Saved saved = save();
    if (side < 2u && kernel_call_lifted(sub_0029F790, NULL, 0u) != 0u &&
        kernel_call_lifted(sub_00298F70, NULL, 0u) == UINT32_MAX)
        *recomp_memory(MOTION_EVENT + side * SIDE_STRIDE, 1u) = 0u;
    restore(saved);
}

/* 0xff930 (spectator_stream_active) and 0xff990 (spectator_stream_frame, via
   0x294c20/0x295630/0x295660) are pure read-only peeks into the current frame's
   stream state, and 0x1d28a0 never yields or pumps networking, so re-querying
   after sub_001D28A0 observes the same gap state the body saw. */
static void stage51_exchange(void)
{
    sub_001D28A0();
    const Saved saved = save();
    if (kernel_call_lifted(sub_000FF930, NULL, 0u) != 0u && kernel_call_lifted(sub_000FF990, NULL, 0u) == 0u)
        for (size_t i = 0u; i < sizeof stage51_triggers / sizeof *stage51_triggers; ++i)
            *recomp_memory(stage51_triggers[i], 1u) = 0u;
    restore(saved);
}

RecompFunction recomp_spectator_stage_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case 0x000c3c60u: return side_reset;
    case 0x001d28a0u: return stage51_exchange;
    default: return NULL;
    }
}
