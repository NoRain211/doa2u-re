/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_data_internal.h"
#include "frame_meter.h"
#include "input_host_win32.h"
#include "overlay_hud.h"

#include <stdio.h>
#include <string.h>

/* Host-only view state for the DOA6-style Skill Info HUD (F4 page switch,
   F5 FIX/RELEASE freeze lock, and presenter snapshot publishing). Lives in its
   own translation unit so rollback resimulation in frame_data.c can never
   mutate or flicker host UI state. */
static uint8_t frame_view_page;
static bool frame_view_locked;
static bool frame_key_page_held, frame_key_lock_held;
static RecompOverlayFrameData frame_locked_snapshot;

void recomp_frame_data_text(unsigned side, RecompFrameDataText *text)
{
    if (text == NULL) return;
    text->frames[0] = '\0';
    text->outcome[0] = '\0';
    text->value[0] = '\0';
    text->tone = RECOMP_HUD_TEXT_VALUE;
    const RecompFrameDataMove *move = recomp_frame_data_move(side);
    if (move == NULL) return;
    if (!move->valid) {
        snprintf(text->frames, sizeof text->frames, "P%u  No Move Yet", side + 1u);
        return;
    }
    if (move->has_priority)
        snprintf(text->frames, sizeof text->frames, "P%u  Str %u  Act %u  Rcv %u  Pri %u",
            side + 1u, move->startup, move->active, move->recovery, move->priority);
    else
        snprintf(text->frames, sizeof text->frames, "P%u  Str %u  Act %u  Rcv %u",
            side + 1u, move->startup, move->active, move->recovery);
    if (move->outcome == RECOMP_FRAME_DATA_NONE) return;
    const char *tag = move->counter == RECOMP_FRAME_DATA_COUNTER_HCH ? " HCH"
        : move->counter == RECOMP_FRAME_DATA_COUNTER_CH ? " CH" : "";
    if (move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN || move->outcome == RECOMP_FRAME_DATA_CRITICAL) {
        snprintf(text->value, sizeof text->value, "%s%s",
            move->outcome == RECOMP_FRAME_DATA_KNOCKDOWN ? "KND" : "CR", tag);
        snprintf(text->outcome, sizeof text->outcome, "On Hit");
        return;
    }
    if (move->advantage > 0) snprintf(text->value, sizeof text->value, "+%d%s", move->advantage, tag);
    else snprintf(text->value, sizeof text->value, "%d%s", move->advantage, tag);
    snprintf(text->outcome, sizeof text->outcome, "%s", move->outcome == RECOMP_FRAME_DATA_HIT ? "On Hit" : "On Guard");
    text->tone = move->advantage > 0 ? RECOMP_HUD_TEXT_POSITIVE
        : move->advantage < 0 ? RECOMP_HUD_TEXT_NEGATIVE : RECOMP_HUD_TEXT_VALUE;
}

static void frame_fill_live_snapshot(RecompOverlayFrameData *out)
{
    memset(out, 0, sizeof *out);
    const bool online = recomp_frame_data_is_online();
    out->online = online;
    out->page = frame_view_page;
    out->locked = frame_view_locked;
    for (unsigned side = 0u; side < 2u; ++side) {
        const RecompFrameDataMove *m = recomp_frame_data_move(side);
        const RecompFrameLiveSide *l = recomp_frame_data_live_side(side);
        RecompOverlayFighterInfo *dst = &out->side[side];
        dst->valid = m->valid;
        dst->startup = m->startup;
        dst->active = m->active;
        dst->recovery = m->recovery;
        dst->outcome = (uint8_t)m->outcome;
        dst->advantage = (int16_t)m->advantage;
        dst->counter = (uint8_t)m->counter;
        dst->damage = m->damage;
        dst->damage_pct = m->damage_pct;
        dst->combo_damage = l->combo_damage;
        dst->max_combo = l->max_combo;
        dst->crit_damage = l->crit_damage;
        dst->crit_limit = l->crit_limit;
        dst->status = l->status;
        dst->facing = l->facing;
        dst->move_category = m->move_category;
        dst->move_kind = m->move_kind;
        dst->tracking = m->tracking;
    }
    if (!online) recomp_frame_meter_snapshot(&out->meter);
}

void recomp_frame_data_handle_keys(bool page_down, bool lock_down)
{
    if (page_down && !frame_key_page_held)
        frame_view_page = (uint8_t)((frame_view_page + 1u) % RECOMP_FRAME_DATA_PAGES);
    frame_key_page_held = page_down;
    if (lock_down && !frame_key_lock_held) {
        frame_view_locked = !frame_view_locked;
        if (frame_view_locked) frame_fill_live_snapshot(&frame_locked_snapshot);
    }
    frame_key_lock_held = lock_down;
}

void recomp_frame_data_snapshot(RecompOverlayFrameData *out)
{
    if (out == NULL) return;
    if (frame_view_locked) {
        *out = frame_locked_snapshot;
        out->page = frame_view_page;
        out->locked = true;
    } else {
        frame_fill_live_snapshot(out);
    }
    out->visible = recomp_frame_data_panel_visible() &&
        (out->side[0].valid || out->side[1].valid ||
         (!recomp_frame_data_is_online() && recomp_frame_data_clock() > 0u));
}

void recomp_frame_data_view_reset(void)
{
    frame_view_locked = false;
    memset(&frame_locked_snapshot, 0, sizeof frame_locked_snapshot);
    recomp_overlay_hud_publish_frame_data(NULL);
}

/* Publishes the DOA6-style Skill Info + Frame Meter snapshot to the presenter's
   Dear ImGui overlay once per presented frame (overlay_hud.h). Nothing is
   queued into the game's 2D sprite list. */
static void frame_data_draw(void)
{
    const RecompFramePresentStatus status = recomp_frame_data_present_poll();
    if (status == RECOMP_FRAME_PRESENT_RESET) {
        recomp_frame_data_view_reset();
        return;
    }
    if (status == RECOMP_FRAME_PRESENT_HIDE) {
        recomp_overlay_hud_publish_frame_data(NULL);
        return;
    }
    /* Ignore F4/F5 while Alt is held (so Alt+F4 never cycles pages) or when
       the player bound F4/F5 to a game button. */
    const bool alt = recomp_input_host_key(RECOMP_INPUT_HOST_KEY_ALT);
    const bool f4 = !alt && !recomp_input_host_key_bound(RECOMP_INPUT_HOST_KEY_F4) &&
        recomp_input_host_key(RECOMP_INPUT_HOST_KEY_F4);
    const bool f5 = !alt && !recomp_input_host_key_bound(RECOMP_INPUT_HOST_KEY_F5) &&
        recomp_input_host_key(RECOMP_INPUT_HOST_KEY_F5);
    recomp_frame_data_handle_keys(f4, f5);
    RecompOverlayFrameData snapshot;
    recomp_frame_data_snapshot(&snapshot);
    recomp_overlay_hud_publish_frame_data(&snapshot);
}

void recomp_frame_data_view_sync(bool on)
{
    if (on) recomp_hud_text_add_draw(frame_data_draw);
    else {
        recomp_hud_text_remove_draw(frame_data_draw);
        recomp_overlay_hud_publish_frame_data(NULL);
    }
}

void recomp_frame_data_view_install(bool on)
{
    frame_view_page = RECOMP_FRAME_DATA_PAGE_LEFT;
    frame_key_page_held = frame_key_lock_held = false;
    recomp_frame_data_view_reset();
    recomp_frame_data_view_sync(on);
}
