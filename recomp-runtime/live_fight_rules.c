/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_fight_rules.h"

#include "runtime.h" /* RECOMP_XBOX_RAM_SIZE */

#include <string.h>

/* A virtual address is 10.x.y.z in network order. Reading it as a host number
   would order the octets backwards on a little-endian host, so compare the
   stored bytes as the number they spell, on any host. */
static uint32_t address_number(uint32_t ina)
{
    uint8_t b[4];
    memcpy(b, &ina, sizeof b);
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

unsigned recomp_live_player_index(uint32_t local_ina, uint32_t opponent_ina)
{
    return address_number(local_ina) < address_number(opponent_ina) ? 0u : 1u;
}

uint16_t recomp_live_pad_add_stop(uint16_t buttons)
{
    return (uint16_t)(buttons | RECOMP_LIVE_STOP_BUTTON);
}

uint16_t recomp_live_pad_mask_stop(uint16_t buttons)
{
    return (uint16_t)(buttons & (uint16_t)~RECOMP_LIVE_STOP_BUTTON);
}

bool recomp_live_pads_carry_stop(uint16_t local, uint16_t remote)
{
    return ((local | remote) & RECOMP_LIVE_STOP_BUTTON) != 0u;
}

uint32_t recomp_live_window(bool round_live, bool save_overlay, uint32_t frame)
{
    /* The fight holds still until lockstep batch 10 (game_mode_match_update),
       and a rematch saves meanwhile. */
    return round_live && !save_overlay && frame >= 10u ? RECOMP_ROLLBACK_WINDOW : 0u;
}

/* Each side's Live layer, profile, HUD and draw state differ by design, as
   do the cloth and stage effects keyed to frames since boot, so hash only
   the fight: the match and fighter block, the battle state and the game's
   Mersenne Twister (0x8a5768, 625 words). */
static const RecompRamRange kept[] = {
    {0x00863a8cu, 0x0087d56cu}, /* up to g_game_mode_frame_counter, frames since boot */
    {0x0087d570u, 0x0087f53cu},
    {0x008a3968u, 0x008a396cu}, /* g_battle_state */
    {0x008a5768u, 0x008a612cu},
};
/* Inside the block, what each player's own widescreen and 5.1 choices
   shape, which the fight never reads back: camera_setup_view_cone's copy
   of the camera (16:9 frames it from elsewhere), its field of view and
   view cone, the D3D world, view and projection matrices and a
   view-projection one, the music track and the counter that rotates it
   (0x879bf0: every match load advances it, and it skips tracks this side's
   save has not unlocked). Each side's pause menu is
   local too: g_pause_menu_player (0x878390, the side whose menu is open)
   and g_pause_menu_open (0x87ae02) are written by the pause poll
   (pause_menu_poll 0xdbb90 -> pause_menu_open 0xdbb50) and read only by
   the menu (pause_menu_page_update 0xdb400), the HUD and draw code, never
   by a fight update, so a pause on one side alone leaves both fights
   identical. The same holds for g_language (0x878393, set by Options ->
   Language and read only by localized text and menu draws) and g_launch_data
   (0x879cf0-0x87a8f0, XAPI's 3072-byte LAUNCH_DATA buffer, read at boot by
   game_init 0xff312 / FUN_000dab30 and written only by relaunch/dashboard/Live
   menu UI 0xda4d0, 0x26960, 0x1368e0, 0x12fbb0, 0x2ac7a0-0x2afee0; 0x87a8f0 is
   the next battle global, read by battle_state_round_result 0xcebc7).
   Also what the title and menu demo scenes leave behind (marked "demo"):
   their manager's state (0x87d578-0x87d644, 0x87f2b0-0x87f51c; the scene
   is picked at random) and the fight state their fights write and a Live
   fight's first frames do not: copies of fighter positions, vectors,
   matrix rows and the last scene's partner record and winner.
   Two sides with different menu histories differ there from frame 0; a
   fresh runner holds zeros in that fight state. Each run is a span where
   two runners' desync dumps differed, rounded out to whole dwords (each
   scene leaves different values, so different bytes of a field differ)
   unless that would take in a byte the fight or the select screen reads;
   those bytes (0x877c94-0x877cb8, 0x87d3b7, 0x87d498-0x87d49d, 0x87d5a4,
   0x87d63c, 0x87f51d) stay in. Inside the first, the demo bytes 0x877c96
   and 0x877ca4-0x877ca5 go: the latter is read only by 0x53680, which
   fighter_render_task calls to draw.
   The match load keeps two stages loaded (its cache at 0x8a3fec) and puts a
   new one in whichever slot is free, so which slot holds the stage
   (g_stage_slot, 0x8783a9) and what the other holds (g_stage_ids,
   0x87cfa4) follow each side's earlier fights; the fight reads the stage
   through the slot, so both sides play the same one.
   A fighter's model has two slots per side in the same way (its cache at
   0x8a3fac): 0xd54d0 takes the side's other slot when that one already holds
   the character and costume, so the slot each side's model is in (the side
   record's +0x22, 0x87ae52 and 0x87aee6) follows each runner's earlier
   matches. The fight reads the model's sections through the slot
   (char_data_section 0xd3360), and their pointers already stay out.
   Offline 2P Versus's stage rotation (0x8783b5) and its Tag (0x87d3ec) and
   Team (0x87d48c) siblings in FUN_000c7c80 are never read in Live (DAT_00877c9b
   is 1 online), and the attack hitbox radii 0x87d408-0x87d480 are read only for
   the slots a move turns on, whose positions (0x877cb8) already stay out.
   Also per-player or never read by a Live fight: g_language (0x878393, UI/HUD
   text only); XGetLaunchInfo's result (0x877ca8), launch type (0x87d230) and
   3 KB LAUNCH_DATA buffer (0x879cf0-0x87a8f0); the dynamic XPhysicalAlloc /
   VirtualAlloc and model-section pointer table (0x87cfc0-0x87d0c8, written by
   FUN_000d8500, fighter_slot_model_setup and FUN_00282390); write-only round-end
   and offline 1P bytes (0x877c98-0x877c9a, 0x877cb5, 0x8783a0-0x8783a2, zero
   readers in the XBE); offline continue countdown (0x879c58), ladder check
   (0x87d3f0-0x87d3f2) and score/win accumulators (0x87d3f8-0x87d400); the
   HUD-only stage-effect flash flag (0x87d22c, written using CRT _rand() in
   FUN_00188d90); and the full demo scene manager block (0x87f534-0x87f53c,
   whose 0x87f537 and 0x87f53b bytes demo_scene_state_reset leaves behind).
   Sorted, inside kept. */
static const RecompRamRange own[] = {
    {0x00877c24u, 0x00877c28u}, {0x00877c6cu, 0x00877c70u}, /* g_view_half_sin_x */
    {0x00877c78u, 0x00877c94u}, /* demo */
    {0x00877c96u, 0x00877c97u}, /* demo */
    {0x00877c98u, 0x00877c9au}, /* battle_round_end write-only */
    {0x00877ca4u, 0x00877ca6u}, /* demo */
    {0x00877ca8u, 0x00877cacu}, /* g_launch_info_result */
    {0x00877cb5u, 0x00877cb6u}, /* battle_one_human_fight_setup write-only */
    {0x00877cb8u, 0x00877e98u}, /* demo */
    {0x00877e9cu, 0x00877ea0u}, /* g_view_half_tan_y */
    {0x00877ea4u, 0x00877ea8u}, {0x00877eb0u, 0x00877ef0u}, /* the world matrix */
    {0x00877ef4u, 0x00877ef8u}, {0x00878300u, 0x00878304u}, /* g_view_half_sin_y */
    {0x00878390u, 0x00878391u}, /* g_pause_menu_player */
    {0x00878393u, 0x00878394u}, /* g_language: only text and menus read it */
    {0x0087839cu, 0x008783a2u}, /* g_view_half_cos_y, battle_round_end write-only */
    {0x008783a4u, 0x008783a8u}, {0x008783a9u, 0x008783aau}, /* g_stage_slot */
    {0x008783b5u, 0x008783b6u}, /* the 2P stage rotation */
    {0x008783e0u, 0x008783e1u}, {0x008783e8u, 0x008783ecu},
    /* demo: copies of each fighter's position that stage effects read */
    {0x008785f0u, 0x008786ecu}, {0x00878730u, 0x0087876cu}, {0x008787b0u, 0x008787ecu},
    {0x008789f0u, 0x00878aecu}, {0x00878b30u, 0x00878b6cu}, {0x00878bb0u, 0x00878becu},
    {0x008794f0u, 0x008795ecu}, {0x008796f0u, 0x008799f0u},
    {0x00879bf0u, 0x00879bf1u}, /* the music rotation */
    {0x00879bf4u, 0x00879bfcu}, /* g_view_half_tan_x, the field of view */
    {0x00879c00u, 0x00879c04u}, {0x00879c10u, 0x00879c50u}, /* the view matrix */
    {0x00879c58u, 0x00879c59u}, /* g_continue_countdown */
    {0x00879cf0u, 0x0087a8f0u}, /* g_launch_data: XAPI LAUNCH_DATA (boot/relaunch/Live UI only) */
    {0x0087a900u, 0x0087a940u}, /* a view-projection matrix */
    {0x0087ad6cu, 0x0087ad70u}, {0x0087ae02u, 0x0087ae03u}, /* g_pause_menu_open */
    {0x0087ae1cu, 0x0087ae2cu},
    {0x0087ae52u, 0x0087ae53u}, {0x0087aee6u, 0x0087aee7u}, /* each side's model slot */
    {0x0087af5cu, 0x0087af78u}, {0x0087af88u, 0x0087af8cu}, /* demo: fighter 2's record */
    {0x0087bfa0u, 0x0087c7a0u}, /* demo */
    {0x0087cfa4u, 0x0087cfa6u}, /* g_stage_ids */
    {0x0087cfacu, 0x0087cfb0u},
    {0x0087cfc0u, 0x0087d0c8u}, /* dynamic allocator and fighter model-section pointers */
    {0x0087d128u, 0x0087d208u}, /* demo: matrix rows */
    {0x0087d214u, 0x0087d224u}, {0x0087d228u, 0x0087d22du}, /* g_view_half_cos_x, g_hud_stage_flash */
    {0x0087d230u, 0x0087d234u}, /* g_launch_data_type */
    {0x0087d238u, 0x0087d23cu}, /* demo: g_match_winner_side */
    {0x0087d320u, 0x0087d340u}, /* demo: four fighters' bone weight lists */
    {0x0087d344u, 0x0087d35cu}, /* demo */
    {0x0087d360u, 0x0087d3a0u}, /* the projection matrix */
    {0x0087d3a4u, 0x0087d3a8u}, {0x0087d3b4u, 0x0087d3b6u}, /* demo */
    {0x0087d3ecu, 0x0087d3edu}, /* g_tag_stage_rotation_index */
    {0x0087d3f0u, 0x0087d400u}, /* offline ladder, view cone, offline score counters */
    {0x0087d408u, 0x0087d480u}, /* the attack hitbox radii */
    {0x0087d488u, 0x0087d48du}, {0x0087d49eu, 0x0087d4a0u}, /* demo, g_team_stage_rotation_index */
    {0x0087d4e0u, 0x0087d550u}, /* demo */
    {0x0087d578u, 0x0087d5a4u}, {0x0087d5a8u, 0x0087d5dcu}, /* demo: the scene manager */
    {0x0087d618u, 0x0087d63cu}, {0x0087d640u, 0x0087d644u}, /* demo */
    {0x0087f2b0u, 0x0087f51cu}, /* demo: the scene manager */
    {0x0087f534u, 0x0087f53cu}, /* demo: g_demo_scene_active..0x87f53b */
};

/* Every kept span, the ignored gap after it and each own span become one ignored
   range, so the list must fit what recomp_snapshots_hash accepts. */
_Static_assert(sizeof kept / sizeof *kept + 1u + sizeof own / sizeof *own <= RECOMP_SNAPSHOT_HASH_RANGES,
    "recomp_live_hash_ignored would overflow RECOMP_SNAPSHOT_HASH_RANGES");

void recomp_live_hash_spans(const RecompRamRange **kept_spans, size_t *kept_count,
    const RecompRamRange **own_spans, size_t *own_count)
{
    *kept_spans = kept;
    *kept_count = sizeof kept / sizeof *kept;
    *own_spans = own;
    *own_count = sizeof own / sizeof *own;
}

size_t recomp_live_hash_ignored(RecompRamRange *ignored, size_t capacity)
{
    const size_t kept_count = sizeof kept / sizeof *kept, own_count = sizeof own / sizeof *own;
    if (ignored == NULL || capacity < kept_count + 1u + own_count) return 0u;
    size_t count = 0u, from = 0u, next_own = 0u;
    for (size_t i = 0u; i < kept_count; ++i) {
        if (kept[i].start > from) ignored[count++] = (RecompRamRange){from, kept[i].start};
        while (next_own < own_count && own[next_own].start < kept[i].stop) ignored[count++] = own[next_own++];
        from = kept[i].stop;
    }
    if (from < RECOMP_XBOX_RAM_SIZE) ignored[count++] = (RecompRamRange){from, RECOMP_XBOX_RAM_SIZE};
    return count;
}

const char *recomp_live_end_stop_id(RecompLiveEnd end)
{
    switch (end) {
    case RECOMP_LIVE_END_DESYNC: return "rollback:desync";
    case RECOMP_LIVE_END_TIMEOUT: return "rollback:peer-timeout";
    case RECOMP_LIVE_END_REWIND: return "rollback:unrestorable";
    case RECOMP_LIVE_END_PEER_LEFT: return "rollback:peer-left";
    case RECOMP_LIVE_END_PEER_ENDED: return "rollback:peer-ended";
    case RECOMP_LIVE_END_SAVE: return "rollback:save-mispredicted";
    }
    return "rollback:end";
}

const char *recomp_live_end_reason_id(uint8_t reason)
{
    return reason != 0u && reason - 1u <= RECOMP_LIVE_END_SAVE
        ? recomp_live_end_stop_id((RecompLiveEnd)(reason - 1u)) : "reason unknown";
}

bool recomp_live_end_leaves(RecompLiveEnd end)
{
    return end == RECOMP_LIVE_END_TIMEOUT || end == RECOMP_LIVE_END_PEER_LEFT;
}

bool recomp_live_end_session(bool live, RecompLiveEnd end, const RecompLiveEndOps *ops)
{
    if (!live) {
        /* Every other session keeps its own ending: the runner stops, as before. */
        if (ops != NULL && ops->stop_runner != NULL) ops->stop_runner(ops->context, recomp_live_end_stop_id(end));
        return false;
    }
    /* Live: the game's own Live messages and lockstep carry the fight from
       here, so nothing stops the runner. Tell the other player first, while the
       session's route is still bound, unless the end came from them. */
    const bool theirs = end == RECOMP_LIVE_END_PEER_LEFT || end == RECOMP_LIVE_END_PEER_ENDED;
    if (!theirs && ops != NULL && ops->tell_opponent != NULL)
        ops->tell_opponent(ops->context, end);
    if (ops != NULL && ops->hand_back != NULL) ops->hand_back(ops->context, recomp_live_end_stop_id(end));
    return true;
}
