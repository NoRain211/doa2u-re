/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_fight.h"

#include "game_state.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "runtime.h"

#include <stdio.h>
#include <string.h>

/* A Live fight runs on rollback instead of the game's delay-based lockstep
   (docs/rollback-netcode.md, docs/xbox-live.md). Four guest functions carry it:

   - online_lockstep_frame 0x298930 (cdecl, 1 argument) hands the fight its
     pads from the lockstep ring. In a session the session's two pads are
     copied into the virtual pad slots instead, so both sides simulate the
     same inputs, and the batch counter advances one per frame, which is what
     the fight reseeds its Mersenne Twister from.
   - battle_online_round_start 0xd1000 (cdecl, returns 1 when aborted) runs
     once per match before its first round and waits for the peer's ready
     handshake. Letting it run keeps the game's session messages; the session
     starts on the first frame boundary after it returns, so both sides begin
     from the released state.
     The title and menu demo scenes (their manager at 0x87f534) run real
     fights with up to four fighters and leave their poses in
     g_fighter_bone_matrices; a fight writes only the bones its own models
     have, so each side would start with what its last demo scene left. The
     four banks are zeroed here, before the session's first save. (The match
     load, battle_start_fight 0xce050, would be the natural place, but the
     program reaches it by a direct tail call that no lookup sees.)
     Other leftovers go with them, each of which made two sides with
     different histories fail the first check: g_cpu_ai_level 0x87d0d4, which
     an offline fight sets and a Live fight neither writes nor reads (the
     round's level update skips it while the player flag 0x8783a8 is 1); the
     KO replay's position, which every replay ends at 299; the hurtbox slots a
     move leaves off, which nothing clears and only the slots a move turns on
     are read from; and fighters 2 and 3's bone banks, which a Tag match
     leaves and a Single match never rewrites.
   - online_lockstep_request_stop 0x293980 (cdecl) asks the game's lockstep to
     stop at the match end. In a session the request rides this side's next
     session pad and both sides reset the lockstep on that frame, so the stop
     lands on the same frame on both sides.
   - online_seed_random_from_session 0x127a00 seeds the fight RNG, which the
     rollback snapshots carry. The game's seed adds g_lockstep_batch, the
     number of lockstep batches this side happened to have exchanged when the
     scene reached the call. That matched on one machine, but across two peers
     the batches differ, the seeds differ, and every fight desynced at its
     first check. The hook seeds with the shared lockstep token and session
     key, and zeroes only the batch.

   The pads' guest state: g_pad_state 0xa94a70 holds
   0x30-byte pads, slot 5 the local and slot 6 the remote fighter. */

enum {
    PAD_STATE = 0x00a94a70u,        /* g_pad_state */
    PAD_BYTES = 0x30u,
    LOCAL_PAD_SLOT = 5u,
    REMOTE_PAD_SLOT = 6u,
    LOCKSTEP_STALLED = 0x00f0a540u, /* g_lockstep_stalled */
    LOCKSTEP_BATCH = 0x00f0a560u,   /* g_lockstep_batch */
    LOCKSTEP_RESET = 0x002936a0u,   /* online_lockstep_reset */
};

/* Zeroed at each match's round start, before the session's first save. */
static const struct { uint32_t address, bytes; } leftovers[] = {
    {0x00875c20u, 4u * 0x800u}, /* g_fighter_bone_matrices: 4 fighters, 32 bones */
    {0x00877f00u, 32u * 0x20u}, /* capsule hurtbox ends: 2 fighters, 16 slots */
    {0x00878310u, 32u * 4u},    /* sphere hurtbox radii */
    {0x00878bf0u, 2u * 0x400u}, /* fighters 2 and 3's bone positions, this frame and last */
    {0x008797f0u, 2u * 0x200u}, /* fighters 2 and 3's bone positions */
    {0x0087a948u, 32u * 0x10u}, /* sphere hurtbox centres */
    {0x0087ad80u, 32u * 4u},    /* capsule hurtbox radii */
    {0x0087ae2cu, 2u},          /* the KO replay's frame */
    {0x0087bfa0u, 2u * 0x800u}, /* fighters 2 and 3's second bone bank */
    {0x0087d0d4u, 1u},          /* g_cpu_ai_level */
    {0x0087d25cu, 4u},          /* the KO replay's position */
};

/* The program's own bodies, which every hook falls back to. */
extern void sub_00298930(void); /* online_lockstep_frame */
extern void sub_000D1000(void); /* battle_online_round_start */
extern void sub_00293980(void); /* online_lockstep_request_stop */
extern void sub_00127A00(void); /* online_seed_random_from_session */

/* Both sides, at the start of the session frame whose pads carry the stop. */
void recomp_live_stop_lockstep(void)
{
    kernel_call_guest(LOCKSTEP_RESET, NULL, 0u);
}

static void live_lockstep_frame(void)
{
    if (!recomp_live_rollback_active()) {
        sub_00298930();
        return;
    }
    /* The active guest port (g_frontend_active_pad, usually 0) is this console's own
       controller and the other port (1 when active is 0, else 0) is the opponent's, on both
       sides (recomp_netplay_session_pad), so the pause menu stays local. The fight reads the
       virtual slots, local first, on every player index. */
    const uint32_t local_port = recomp_game_active_pad();
    const uint32_t remote_port = local_port == 0u ? 1u : 0u;
    memcpy(recomp_memory(PAD_STATE + LOCAL_PAD_SLOT * PAD_BYTES, PAD_BYTES),
        recomp_memory(PAD_STATE + local_port * PAD_BYTES, PAD_BYTES), PAD_BYTES);
    memcpy(recomp_memory(PAD_STATE + REMOTE_PAD_SLOT * PAD_BYTES, PAD_BYTES),
        recomp_memory(PAD_STATE + remote_port * PAD_BYTES, PAD_BYTES), PAD_BYTES);
    *recomp_memory_u32(LOCKSTEP_STALLED) = 0u;
    ++*recomp_memory_u32(LOCKSTEP_BATCH);
    kernel_return_caller_cleanup(0u);
}

static void live_round_start(void)
{
    uint32_t local = 0u, opponent = 0u;
    sub_000D1000();
    /* Aborted (the peer left or the handshake failed): there is no fight to
       roll back, so leave the game to its own session messages. */
    if (recomp_runtime.registers.eax != 0u) return;
    for (size_t i = 0u; i < sizeof leftovers / sizeof *leftovers; ++i)
        memset(recomp_memory(leftovers[i].address, leftovers[i].bytes), 0, leftovers[i].bytes);
    if (recomp_game_live_fight_pair(&local, &opponent)) recomp_live_round_started(opponent);
    else
        fprintf(stderr, "recomp live: the session names no lockstep fighter pair; "
            "the game keeps its own lockstep\n");
}

static void live_request_stop(void)
{
    if (!recomp_live_rollback_active()) {
        sub_00293980();
        return;
    }
    recomp_live_request_stop();
    kernel_return_caller_cleanup(0u);
}

/* The game's seed is the lockstep token plus the session key plus
   g_lockstep_batch. The token and key are shared by both peers, but the batch
   is how many exchanges this side had run when the scene reached the call; it
   need not match the other peer's. Zero it for the call so the seed uses only
   the shared values, then put the exchange's count back. */
static void live_seed_random(void)
{
    uint32_t *batch = recomp_memory_u32(LOCKSTEP_BATCH);
    const uint32_t saved = *batch;
    *batch = 0u;
    sub_00127A00();
    *batch = saved;
}

RecompFunction recomp_live_fight_lookup(uint32_t guest_address)
{
    if (!recomp_netplay_session_live()) return NULL;
    switch (guest_address) {
    case 0x00298930u: return live_lockstep_frame;
    case 0x000d1000u: return live_round_start;
    case 0x00293980u: return live_request_stop;
    case 0x00127a00u: return live_seed_random;
    default: return NULL;
    }
}
