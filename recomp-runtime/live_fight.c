/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_fight.h"

#include "game_state.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "runtime.h"

#include <stdio.h>
#include <string.h>

/* A Live fight runs on rollback instead of the game's delay-based lockstep
   (docs/rollback-netcode.md, docs/xbox-live.md). Five guest functions carry it:

   - online_lockstep_frame 0x298930 (cdecl, 1 argument) hands the fight its
     pads from the lockstep ring. In a session the session's two pads are
     copied into the virtual pad slots instead, so both sides simulate the
     same inputs, and the batch counter advances one per frame, which is what
     the fight reseeds its Mersenne Twister from.
   - battle_online_round_start 0xd1000 (cdecl, returns 1 when aborted) runs
     once per match before its first round and waits for the peer's ready
     handshake. Letting it run keeps the game's session messages; the session
     starts on the first frame boundary after it returns, so both sides begin
     from the released state. Its last act (0xd1205) resumes the fight tasks,
     which step once before that boundary, so recomp_live_round_started
     clears the pads they read first.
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
     are read from; fighters 2 and 3's bone banks, which a Tag match
     leaves and a Single match never rewrites; g_side_has_two_human_pads
     (0x878398, 2 bytes), which offline 4P Tag sets and Live never clears;
     g_team_battle_rosters (0x87ad3c, 44 bytes) outside Team Battle (mode 8),
     which select_init_new_match_online leaves untouched; and
     g_round_end_banner_id (0x87d492), which starts at 0x00 on a fresh boot
     until battle_round_end resets it to the 0xff no-banner sentinel.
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
     game_mode_match_update 0xdb030 reseeds the same RNG every frame once the
     batch reaches 10, from the session key, the lockstep token,
     g_online_match_seq and the live batch. The game's lockstep start zeroes the
     batch, but its own exchanges run on until the round handshake returns, a
     count each side reaches separately, so the session zeroes it again where
     it starts (recomp_live_reset_lockstep_batch). The session's frames then
     add one each on both sides.
   - fighter_should_crouch_after_move 0x11810 (cdecl, 1 argument: side) checks
     the human input ring while g_match_side_setup[side] is non-zero, and
     otherwise falls through to a CPU branch that calls MSVC CRT _rand()
     (0x3352a4), whose per-thread LCG is never synced across peers. When a
     Live match is decided, battle_state_round_result clears both human flags
     before the winner finishes their final move; if that move ends with
     command 'I' (0x49), the winner hits the _rand() coin flip and crouches
     before their victory pose on one peer only. In an active Live session,
     return 0 instead of running the CPU _rand() fallback.

   - lockstep_set_requested_delay_batches 0x293a60 and
     lockstep_set_requested_batch_frames 0x293a90 (cdecl, 1 argument each)
     store the shape the host's next lockstep start (0x29c7b0) sends; the
     guest copies it. Every caller (0xd17fc, 0xd2145, 0xd25a8, and 0x2ab62a
     where the Live menu moves into a match) passes the delay the QoS round
     trip asks for, then 1 frame a batch. The game clamps the delay to 7
     frames, which it asks for from 167 ms and which carry a round trip to
     about 220 ms. Past that, frames stall on the other side's pad, and a
     stalled frame returns before it reads this side's pad, so presses are
     lost. The hooks store recomp_live_lockstep_shape's frames and batches
     instead, which differ from the game's only above 7 frames (201 ms).

   The pads' guest state: g_pad_state 0xa94a70 holds
   0x30-byte pads, slot 5 the local and slot 6 the remote fighter. */

enum {
    PAD_STATE = 0x00a94a70u,        /* g_pad_state */
    PAD_BYTES = 0x30u,
    LOCAL_PAD_SLOT = 5u,
    REMOTE_PAD_SLOT = 6u,
    LOCKSTEP_STALLED = 0x00f0a540u, /* g_lockstep_stalled */
    LOCKSTEP_BATCH = 0x00f0a560u,   /* g_lockstep_batch */
    LOCKSTEP_TOKEN = 0x00f09b88u,   /* the lockstep token */
    SESSION_KEY = 0x00f21cdcu,      /* two words */
    ONLINE_MATCH_SEQ = 0x00f19a57u, /* g_online_match_seq */
    LOCKSTEP_RESET = 0x002936a0u,   /* online_lockstep_reset */
    MATCH_SIDE_SETUP = 0x0087ae30u, /* g_match_side_setup: 1 while human-controlled */
    FIGHTER_STRIDE = 0x94u,
    BATTLE_GAME_MODE = 0x0087cfa0u, /* g_battle_game_mode */
    BATTLE_MODE_TEAM = 8u,
    TEAM_BATTLE_ROSTERS = 0x0087ad3cu, /* g_team_battle_rosters: 2 teams x 22 bytes */
    TEAM_BATTLE_ROSTERS_BYTES = 0x2cu,
    ROUND_END_BANNER = 0x0087d492u, /* g_round_end_banner_id: 0xff when no banner pending */
    LOCKSTEP_NEXT_DELAY = 0x00f0a734u,  /* the next start's delay in batches */
    LOCKSTEP_NEXT_FRAMES = 0x00f09a54u, /* the next start's frames per batch */
};

/* Zeroed at each match's round start, before the session's first save. */
static const struct { uint32_t address, bytes; } leftovers[] = {
    {0x00875c20u, 4u * 0x800u}, /* g_fighter_bone_matrices: 4 fighters, 32 bones */
    {0x00877f00u, 32u * 0x20u}, /* capsule hurtbox ends: 2 fighters, 16 slots */
    {0x00878310u, 32u * 4u},    /* sphere hurtbox radii */
    {0x00878398u, 2u},          /* g_side_has_two_human_pads: offline 4P Tag only */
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
extern void sub_00011810(void); /* fighter_should_crouch_after_move */
extern void sub_00294C90(void); /* online_msg10_load_ring_record */
extern void sub_00295250(void); /* online_msg10_stream_end */
extern void sub_00295720(void); /* online_msg10_stream_end_match */

/* DOA TV publisher hooks (live_tv.c). Weak fallbacks keep live_fight_test standalone. */
void recomp_live_tv_on_msg10_record(const uint8_t *record, uint32_t record_size);
void recomp_live_tv_on_msg10_end(void);
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_tv_on_msg10_record=_recomp_live_tv_on_msg10_record_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_tv_on_msg10_end=_recomp_live_tv_on_msg10_end_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_tv_on_msg10_record=recomp_live_tv_on_msg10_record_unbound")
#pragma comment(linker, "/alternatename:recomp_live_tv_on_msg10_end=recomp_live_tv_on_msg10_end_unbound")
#endif
void recomp_live_tv_on_msg10_record_unbound(const uint8_t *record, uint32_t record_size)
{
    (void)record;
    (void)record_size;
}
void recomp_live_tv_on_msg10_end_unbound(void) {}
#else
__attribute__((weak)) void recomp_live_tv_on_msg10_record(const uint8_t *record, uint32_t record_size)
{
    (void)record;
    (void)record_size;
}
__attribute__((weak)) void recomp_live_tv_on_msg10_end(void) {}
#endif

/* Audited pure-draw passes skipped on hidden rollback rerun frames
   (recomp_live_skip_hidden_draw): zero game RNG (mt19937), zero kept[]
   writes, exact RET N stack cleanup verified against /DOA2.xbe. 0x288aa0
   and 0x288e40 skip in game_render_draw.c; 0x000b0600 skips in
   game_hud_text.c.
   Some skipped bodies do call CRT _rand (0x3352a4): draw_stage_twinkle_points
   directly, and fighter_draw (0x5b490, via 0x60d40) under
   fighter_draw_secondary and the mirror and shadow passes. Its LCG at
   ptd+0x14 is snapshotted guest RAM, so a skip leaves it at a different value
   after a hidden rerun. That is safe only while no gameplay path reads _rand
   in a Live session: the one known reader, the 0x11810 CPU crouch fallback,
   is hooked above, and _rand is time-seeded per peer, so it never matched
   across peers. */
#define RECOMP_HIDDEN_DRAW_SKIP(hex, ret_bytes) \
    extern void sub_##hex(void); \
    static void skip_##hex(void) \
    { \
        if (!recomp_live_skip_hidden_draw()) { \
            sub_##hex(); \
            return; \
        } \
        recomp_runtime.registers.esp += 4u + (ret_bytes); \
    }

/* Core 3D model draw family (remaining 8 of 10). */
RECOMP_HIDDEN_DRAW_SKIP(00288C00, 0u)  /* model_draw_flags (RET) */
RECOMP_HIDDEN_DRAW_SKIP(002890F0, 4u)  /* model_draw_faded_nocull (RET 4) */
RECOMP_HIDDEN_DRAW_SKIP(00288540, 8u)  /* model_draw_instances_random_alpha (RET 8) */
RECOMP_HIDDEN_DRAW_SKIP(00288690, 8u)  /* model_draw_instances_alpha (RET 8) */
RECOMP_HIDDEN_DRAW_SKIP(002883D0, 8u)  /* RET 8 */
RECOMP_HIDDEN_DRAW_SKIP(002880F0, 8u)  /* RET 8 */
RECOMP_HIDDEN_DRAW_SKIP(002887D0, 8u)  /* RET 8 */
RECOMP_HIDDEN_DRAW_SKIP(00288200, 12u) /* RET 0xc */

/* Secondary fighter draw (tail-jumps to fighter_draw, cdecl RET). */
RECOMP_HIDDEN_DRAW_SKIP(0005B9C0, 0u)  /* fighter_draw_secondary */

/* Offscreen mirror, shadow-map, bloom and distortion passes (11 functions). */
RECOMP_HIDDEN_DRAW_SKIP(00278720, 0u)  /* stage_shadow_map_render (RET) */
RECOMP_HIDDEN_DRAW_SKIP(0026D3E0, 0u)  /* water_mirror_render (RET) */
RECOMP_HIDDEN_DRAW_SKIP(002811E0, 0u)  /* plane_mirror_render (RET) */
RECOMP_HIDDEN_DRAW_SKIP(001FAAF0, 0u)  /* RET */
RECOMP_HIDDEN_DRAW_SKIP(00193A10, 0u)  /* RET */
RECOMP_HIDDEN_DRAW_SKIP(001EE9C0, 0u)  /* RET */
RECOMP_HIDDEN_DRAW_SKIP(001AF520, 0u)  /* RET */
RECOMP_HIDDEN_DRAW_SKIP(00276830, 0u)  /* bloom_apply_back_buffer (RET) */
RECOMP_HIDDEN_DRAW_SKIP(002768A0, 0u)  /* bloom_apply_glow_source (RET) */
RECOMP_HIDDEN_DRAW_SKIP(0027BE10, 8u)  /* RET 8 */
RECOMP_HIDDEN_DRAW_SKIP(0027C400, 4u)  /* RET 4 */

/* Fighter mesh list and attachment skinning/draw (cdecl RET). */
RECOMP_HIDDEN_DRAW_SKIP(0005AEF0, 0u)  /* fighter_mesh_draw_list */
RECOMP_HIDDEN_DRAW_SKIP(00063940, 0u)  /* bone_skin_matrix_build */
RECOMP_HIDDEN_DRAW_SKIP(00063840, 0u)  /* fighter_attachments_draw */

/* Lens flare visibility test (cdecl RET). */
RECOMP_HIDDEN_DRAW_SKIP(00276D40, 0u)  /* flare_poll_and_start_visibility_test */

/* Stage snowfall and point-sprite draws (cdecl RET). */
RECOMP_HIDDEN_DRAW_SKIP(001A54A0, 0u)  /* white_storm_snowfall_draw */
RECOMP_HIDDEN_DRAW_SKIP(001ED3A0, 0u)  /* koku_an_snowfall_draw */
RECOMP_HIDDEN_DRAW_SKIP(002660A0, 0u)  /* stage_points_draw */
RECOMP_HIDDEN_DRAW_SKIP(0025AEE0, 0u)  /* draw_stage_twinkle_points */

/* Stage-object draw primitives below 0x288000, called directly from stage
   updates and effects. Void; they write only the render state at
   0xea6660-0xea6720, D3D state copies at 0x355xxx, and per-frame queue
   blocks, all of which render_reset_frame_queues and render_reset_d3d_state
   rebuild each frame. No matrix stack writes. */
RECOMP_HIDDEN_DRAW_SKIP(002878B0, 4u)  /* model_draw_ex (RET 4) */
RECOMP_HIDDEN_DRAW_SKIP(00287B20, 4u)  /* model_queue_draw_alpha (RET 4) */
RECOMP_HIDDEN_DRAW_SKIP(00287C20, 0u)  /* model_draw_strips_immediate (RET) */
RECOMP_HIDDEN_DRAW_SKIP(00287DD0, 4u)  /* model_draw_instances (RET 4) */
RECOMP_HIDDEN_DRAW_SKIP(00287F10, 8u)  /* model_draw_instances_flags (RET 8) */

/* Stage effect passes (RET). water_draw and stage_effect_bump_draw touch only
   their own constant-initialised statics (water_draw also renormalises its
   private water plane normal at 0xe5b418-0xe5b420) and D3D state;
   stage_draw_point_sprites and stage25_draw_uv_scroll_layers bracket their
   matrix work in a push/pop pair. */
RECOMP_HIDDEN_DRAW_SKIP(0026C980, 0u)  /* water_draw */
RECOMP_HIDDEN_DRAW_SKIP(002807F0, 0u)  /* stage_effect_bump_draw */
RECOMP_HIDDEN_DRAW_SKIP(00234420, 0u)  /* stage_draw_point_sprites */
RECOMP_HIDDEN_DRAW_SKIP(001AA820, 0u)  /* stage25_draw_uv_scroll_layers */

#undef RECOMP_HIDDEN_DRAW_SKIP

/* fighter_render_task (0x5a740, cdecl RET): still simulates cloth/hair/strands
   and updates state, while setting bit 15 (0x8000) in param_3 (esp + 12) so
   mesh draw submission skips on hidden frames. Caller stack is restored. */
extern void sub_0005A740(void);
static void live_fighter_render_task(void)
{
    if (!recomp_live_skip_hidden_draw()) {
        sub_0005A740();
        return;
    }
    const uint32_t options_arg = recomp_runtime.registers.esp + 12u;
    uint32_t *const slot = recomp_memory_u32(options_arg);
    const uint32_t saved = *slot;
    *slot = saved | 0x8000u;
    sub_0005A740();
    *recomp_memory_u32(options_arg) = saved;
}

/* fighter_stencil_shadow_draw_hook (0x632e0, cdecl RET): consumes the pending
   flag at 0x854de0 and skips the stencil shadow passes. */
extern void sub_000632E0(void);
static void live_fighter_stencil_shadow_draw(void)
{
    if (!recomp_live_skip_hidden_draw()) {
        sub_000632E0();
        return;
    }
    *recomp_memory(0x00854de0u, 1u) = 0u;
    recomp_runtime.registers.esp += 4u;
}

/* Both sides, at the start of the session frame whose pads carry the stop. */
void recomp_live_stop_lockstep(void)
{
    /* The reset also puts the next start's shape back to 3 batches of 1
       frame, which the game's own stop (0x298b9d) leaves alone. Only the
       menu transition (0x2ab5b0) and Tag and Team Battle swaps set it again,
       so a lockstep started before either would run at 3 at any round trip. */
    const uint32_t delay = *recomp_memory_u32(LOCKSTEP_NEXT_DELAY);
    const uint32_t frames = *recomp_memory_u32(LOCKSTEP_NEXT_FRAMES);
    kernel_call_guest(LOCKSTEP_RESET, NULL, 0u);
    *recomp_memory_u32(LOCKSTEP_NEXT_DELAY) = delay;
    *recomp_memory_u32(LOCKSTEP_NEXT_FRAMES) = frames;
}

void recomp_live_reset_lockstep_batch(void)
{
    *recomp_memory_u32(LOCKSTEP_BATCH) = 0u;
}

RecompLiveSeedInputs recomp_live_seed_inputs(void)
{
    RecompLiveSeedInputs in;
    in.key0 = *recomp_memory_u32(SESSION_KEY);
    in.key1 = *recomp_memory_u32(SESSION_KEY + 4u);
    in.token = *recomp_memory_u32(LOCKSTEP_TOKEN);
    in.batch = *recomp_memory_u32(LOCKSTEP_BATCH);
    memcpy(&in.match_seq, recomp_memory(ONLINE_MATCH_SEQ, 4u), 4u); /* unaligned */
    return in;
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

static uint32_t lockstep_frames = 1u;

static void live_lockstep_set_delay(void)
{
    uint32_t delay;
    recomp_live_lockstep_shape((int32_t)kernel_arg(1u), &lockstep_frames, &delay);
    *recomp_memory_u32(LOCKSTEP_NEXT_DELAY) = delay;
    kernel_return_caller_cleanup(delay);
}

/* Every caller passes 1 right after the delay, which chose the frames. */
static void live_lockstep_set_batch_frames(void)
{
    *recomp_memory_u32(LOCKSTEP_NEXT_FRAMES) = lockstep_frames;
    kernel_return_caller_cleanup(lockstep_frames);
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
    if (*recomp_memory(BATTLE_GAME_MODE, 1u) != BATTLE_MODE_TEAM)
        memset(recomp_memory(TEAM_BATTLE_ROSTERS, TEAM_BATTLE_ROSTERS_BYTES), 0, TEAM_BATTLE_ROSTERS_BYTES);
    *recomp_memory(ROUND_END_BANNER, 1u) = 0xffu;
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

static void live_should_crouch_after_move(void)
{
    if (recomp_live_rollback_active()) {
        const uint32_t side = kernel_arg(1u);
        if (side < 2u && *recomp_memory(MATCH_SIDE_SETUP + side * FIGHTER_STRIDE, 1u) == 0u) {
            kernel_return_caller_cleanup(0u);
            return;
        }
    }
    sub_00011810();
}

/* DOA TV on-demand msg10 capture: online_msg10_load_ring_record (cdecl) fills
   the complete msg10 state record built every 5 frames by FUN_00295390. Capture
   those exact bytes right after the fill and upload when watched. */
static void live_msg10_load_ring_record(void)
{
    const uint32_t record_addr = kernel_arg(1u);
    sub_00294C90();
    if (record_addr != 0u) {
        const uint32_t size = *recomp_memory_u32(record_addr + 0x14u);
        if (size >= 0x18u && size <= 0x200u)
            recomp_live_tv_on_msg10_record(recomp_memory(record_addr, size), size);
    }
}

static void live_msg10_end_a(void)
{
    sub_00295250();
    recomp_live_tv_on_msg10_end();
}

static void live_msg10_end_b(void)
{
    sub_00295720();
    recomp_live_tv_on_msg10_end();
}

RecompFunction recomp_live_fight_lookup(uint32_t guest_address)
{
    if (recomp_netplay_session_live()) {
        switch (guest_address) {
        case 0x00298930u: return live_lockstep_frame;
        case 0x000d1000u: return live_round_start;
        case 0x00293980u: return live_request_stop;
        case 0x00293a60u: return live_lockstep_set_delay;
        case 0x00293a90u: return live_lockstep_set_batch_frames;
        case 0x00127a00u: return live_seed_random;
        case 0x00011810u: return live_should_crouch_after_move;
        case 0x00294c90u: return live_msg10_load_ring_record;
        case 0x00295250u: return live_msg10_end_a;
        case 0x00295720u: return live_msg10_end_b;
        default: break;
        }
    }
    if (!recomp_netplay_session_enabled()) return NULL;
    switch (guest_address) {
    /* Core 3D model draw family (0x288aa0 and 0x288e40 skip in game_render_draw.c). */
    case 0x00288c00u: return skip_00288C00;
    case 0x002890f0u: return skip_002890F0;
    case 0x00288540u: return skip_00288540;
    case 0x00288690u: return skip_00288690;
    case 0x002883d0u: return skip_002883D0;
    case 0x002880f0u: return skip_002880F0;
    case 0x002887d0u: return skip_002887D0;
    case 0x00288200u: return skip_00288200;
    /* Secondary fighter draw. */
    case 0x0005b9c0u: return skip_0005B9C0;
    /* Offscreen mirror, shadow-map, bloom and distortion passes. */
    case 0x00278720u: return skip_00278720;
    case 0x0026d3e0u: return skip_0026D3E0;
    case 0x002811e0u: return skip_002811E0;
    case 0x001faaf0u: return skip_001FAAF0;
    case 0x00193a10u: return skip_00193A10;
    case 0x001ee9c0u: return skip_001EE9C0;
    case 0x001af520u: return skip_001AF520;
    case 0x00276830u: return skip_00276830;
    case 0x002768a0u: return skip_002768A0;
    case 0x0027be10u: return skip_0027BE10;
    case 0x0027c400u: return skip_0027C400;
    /* Fighter render task (Option A: keep simulation, set bit 15 skip-draw). */
    case 0x0005a740u: return live_fighter_render_task;
    /* Fighter mesh list, attachment skinning and stencil shadows. */
    case 0x0005aef0u: return skip_0005AEF0;
    case 0x00063940u: return skip_00063940;
    case 0x00063840u: return skip_00063840;
    case 0x000632e0u: return live_fighter_stencil_shadow_draw;
    /* Lens flare visibility test. */
    case 0x00276d40u: return skip_00276D40;
    /* Stage snowfall and point-sprite draws. */
    case 0x001a54a0u: return skip_001A54A0;
    case 0x001ed3a0u: return skip_001ED3A0;
    case 0x002660a0u: return skip_002660A0;
    case 0x0025aee0u: return skip_0025AEE0;
    /* Stage-object draw primitives. */
    case 0x002878b0u: return skip_002878B0;
    case 0x00287b20u: return skip_00287B20;
    case 0x00287c20u: return skip_00287C20;
    case 0x00287dd0u: return skip_00287DD0;
    case 0x00287f10u: return skip_00287F10;
    /* Stage effect passes. */
    case 0x0026c980u: return skip_0026C980;
    case 0x002807f0u: return skip_002807F0;
    case 0x00234420u: return skip_00234420;
    case 0x001aa820u: return skip_001AA820;
    default: return NULL;
    }
}
