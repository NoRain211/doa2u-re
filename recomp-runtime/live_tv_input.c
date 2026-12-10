/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv_internal.h"

#include "game_state.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "live_tv_shadow.h"

#include <stdio.h>
#include <string.h>

enum {
    TV_BTN_DPAD_UP = 0x0001u,
    TV_BTN_DPAD_DOWN = 0x0002u,
    TV_BTN_DPAD_LEFT = 0x0004u,
    TV_BTN_DPAD_RIGHT = 0x0008u,
    TV_BTN_BACK = 0x0020u,
    TV_ANALOG_A = 0u,
    TV_ANALOG_B = 1u,
    TV_ANALOG_X = 2u,
    TV_ANALOG_BLACK = 4u,
    TV_ANALOG_WHITE = 5u,
};

/* Pad edge detector, held-button swallow latch, and native menu cursors. */
static struct {
    uint32_t prev_buttons;
    uint32_t swallow_buttons;
    int search_cursor;
    int search_count;
    int search_substate;
    int friend_cursor;
    int friend_count;
} tv_in;

static bool kid_zero(const uint8_t kid[8])
{
    for (unsigned i = 0u; i < 8u; ++i)
        if (kid[i] != 0u) return false;
    return true;
}

void recomp_live_tv_input_reset(void)
{
    memset(&tv_in, 0, sizeof tv_in);
}

void recomp_live_tv_input_swallow_held(void)
{
    tv_in.swallow_buttons |= tv_in.prev_buttons;
}

/* ---- Fallback text overlay formatting ---------------------------------- */

void recomp_live_tv_format_overlay(RecompOverlayText *text)
{
    recomp_overlay_clear(text);
    RecompLiveTvUiSnapshot snap;
    recomp_live_tv_ui_snapshot(&snap);

    if (snap.mode == RECOMP_LIVE_TV_BROWSER) {
        recomp_overlay_set_title(text, "DOA TV — Live Public Lobbies");
        if (snap.show_notice) recomp_overlay_add_line(text, "%s", snap.notice);
        if (snap.row_count == 0u) {
            recomp_overlay_add_line(text, snap.list_loading ? "Searching for live lobbies..."
                                                            : "No public lobbies online right now.");
        } else {
            const int max_lines = snap.show_notice ? 6 : 7;
            const int start = snap.selected_row >= max_lines ? snap.selected_row - max_lines + 1 : 0;
            for (int i = start; i < (int)snap.row_count && i < start + max_lines; ++i) {
                const RecompLiveTvRow *r = &snap.rows[i];
                const uint32_t cur = r->session.slots[0] + r->session.slots[2];
                const uint32_t cap = cur + r->session.slots[1] + r->session.slots[3];
                const char *sel = i == snap.selected_row ? ">" : " ";
                const bool fight = (r->flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
                const bool full = r->session.slots[1] == 0u;
                if (fight && r->fighter0[0] != '\0' && r->fighter1[0] != '\0') {
                    recomp_overlay_add_line(text, "%s [FIGHT] %s vs %s  (%u/%u%s)  %uv",
                        sel, r->fighter0, r->fighter1, cur, cap, full ? " FULL" : "", r->spectator_count);
                } else {
                    recomp_overlay_add_line(text, "%s [%s] %s  (%u/%u%s)  %uv",
                        sel, fight ? "FIGHT" : "LOBBY", r->session.host.gamertag,
                        cur, cap, full ? " FULL" : "", r->spectator_count);
                }
            }
        }
        recomp_overlay_set_hint(text, "A Spectate   X Refresh   B Close");
        return;
    }

    if (snap.mode == RECOMP_LIVE_TV_WATCHING) {
        if (snap.overlay_hidden && snap.offer_seconds == 0u && !snap.show_notice) return;
        const char *host_name = snap.host_name[0] != '\0' ? snap.host_name : "Lobby";
        char title[RECOMP_OVERLAY_LINE_SIZE];
        snprintf(title, sizeof title, "DOA TV  [%s]  %s  (%u/%u viewers)",
            snap.in_fight ? "LIVE FIGHT" : "BETWEEN MATCHES", host_name,
            (unsigned)snap.watch_viewers, (unsigned)snap.watch_max);
        recomp_overlay_set_title(text, title);
        if (snap.offer_seconds != 0u) {
            recomp_overlay_add_line(text, "SLOT OPEN! Press A to Join now, or B to decline (%us)",
                (unsigned)snap.offer_seconds);
        } else if (snap.waitlist_pos != 0u) {
            recomp_overlay_add_line(text, "Waitlist #%u — waiting for an open slot", (unsigned)snap.waitlist_pos);
        }
        if (snap.show_notice) recomp_overlay_add_line(text, "%s", snap.notice);
        if (snap.offer_seconds != 0u) {
            recomp_overlay_set_hint(text, "A Join Now   B Decline Slot");
        } else {
            recomp_overlay_set_hint(text,
                !snap.open_now ? (snap.waitlist_pos != 0u
                                  ? "A Leave Waitlist   LB/RB Switch   Back Hide UI   B Leave TV"
                                  : "A Join Waitlist   LB/RB Switch   Back Hide UI   B Leave TV")
                               : "A Join Lobby   LB/RB Switch   Back Hide UI   B Leave TV");
        }
        return;
    }

    if (!recomp_live_tv_guest_ready() || !recomp_live_tv_has_backend()) {
        if (snap.show_notice) recomp_overlay_set_hint(text, snap.notice);
        return;
    }
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    const bool menu_shortcuts_ok = screen.live_overlay < 0 && screen.game_mode != 5u &&
        screen.session_players == 0u && screen.match_role < 2u &&
        !recomp_live_tv_real_kid_active() && !recomp_live_rollback_active() &&
        !recomp_game_in_fight() && !recomp_game_round_live();
    if (menu_shortcuts_ok && screen.live_page == TV_PAGE_MAIN_MENU) {
        if (snap.show_notice) recomp_overlay_set_hint(text, snap.notice);
        else if (!recomp_live_tv_native_ui_enabled())
            recomp_overlay_set_hint(text, "RB / Black: DOA TV (Spectate Live Lobbies)");
    } else if (menu_shortcuts_ok && screen.live_page == TV_PAGE_SEARCH_RESULTS &&
        tv_in.search_substate == 3 && tv_in.search_count > 0) {
        recomp_overlay_set_hint(text, snap.show_notice ? snap.notice
                                                       : "RB / Black: Spectate highlighted lobby (keeps slot empty)");
    } else if (menu_shortcuts_ok && screen.live_page == TV_PAGE_FRIEND_LIST) {
        RecompLiveFriend f;
        if (recomp_live_tv_highlighted_friend(tv_in.friend_cursor, &f)) {
            char hint[RECOMP_OVERLAY_HINT_SIZE];
            snprintf(hint, sizeof hint, "%s is Spectating — RB / Black: Watch same lobby", f.gamertag);
            recomp_overlay_set_hint(text, hint);
        }
    } else if (recomp_live_tv_real_kid_active()) {
        const bool is_host = recomp_game_live_is_host();
        const bool can_step_back = recomp_live_tv_can_step_back_now();
        const unsigned viewers = (unsigned)recomp_live_tv_viewer_count();
        char hint[RECOMP_OVERLAY_HINT_SIZE];
        hint[0] = '\0';
        if (snap.show_notice) {
            snprintf(hint, sizeof hint, "%s", snap.notice);
        } else if (!is_host && recomp_live_tv_step_back_queued()) {
            snprintf(hint, sizeof hint, "Viewers: %u   Spectate after match: ON", viewers);
        } else if (!is_host && can_step_back) {
            snprintf(hint, sizeof hint, "Viewers: %u   RB / Black: Step back to Spectate", viewers);
        } else if (viewers > 0u) {
            snprintf(hint, sizeof hint, "DOA TV Viewers: %u", viewers);
        }
        if (hint[0] != '\0') recomp_overlay_set_hint(text, hint);
    }
}

/* ---- Pad filter for overlay & native menu shortcuts -------------------- */

static uint32_t pad_mask(const RecompInputGamepad *pad)
{
    uint32_t mask = pad->buttons;
    if (pad->analog_buttons[TV_ANALOG_A] > RECOMP_INPUT_ANALOG_DOWN) mask |= 0x00010000u;
    if (pad->analog_buttons[TV_ANALOG_B] > RECOMP_INPUT_ANALOG_DOWN) mask |= 0x00020000u;
    if (pad->analog_buttons[TV_ANALOG_X] > RECOMP_INPUT_ANALOG_DOWN) mask |= 0x00040000u;
    if (pad->analog_buttons[TV_ANALOG_BLACK] > RECOMP_INPUT_ANALOG_DOWN) mask |= 0x00100000u;
    if (pad->analog_buttons[TV_ANALOG_WHITE] > RECOMP_INPUT_ANALOG_DOWN) mask |= 0x00200000u;
    if (pad->thumb_ly > 16000) mask |= TV_BTN_DPAD_UP;
    if (pad->thumb_ly < -16000) mask |= TV_BTN_DPAD_DOWN;
    if (pad->thumb_lx < -16000) mask |= TV_BTN_DPAD_LEFT;
    if (pad->thumb_lx > 16000) mask |= TV_BTN_DPAD_RIGHT;
    return mask;
}

static void clear_gamepad(RecompInputGamepad *pad)
{
    pad->buttons = 0u;
    memset(pad->analog_buttons, 0, sizeof pad->analog_buttons);
    pad->thumb_lx = pad->thumb_ly = pad->thumb_rx = pad->thumb_ry = 0;
}

static void strip_swallowed_buttons(RecompInputGamepad *pad, uint32_t mask)
{
    pad->buttons &= (uint16_t)~(mask & 0xffffu);
    if ((mask & 0x00010000u) != 0u) pad->analog_buttons[TV_ANALOG_A] = 0u;
    if ((mask & 0x00020000u) != 0u) pad->analog_buttons[TV_ANALOG_B] = 0u;
    if ((mask & 0x00040000u) != 0u) pad->analog_buttons[TV_ANALOG_X] = 0u;
    if ((mask & 0x00100000u) != 0u) pad->analog_buttons[TV_ANALOG_BLACK] = 0u;
    if ((mask & 0x00200000u) != 0u) pad->analog_buttons[TV_ANALOG_WHITE] = 0u;
    if ((mask & (TV_BTN_DPAD_UP | TV_BTN_DPAD_DOWN)) != 0u) pad->thumb_ly = 0;
    if ((mask & (TV_BTN_DPAD_LEFT | TV_BTN_DPAD_RIGHT)) != 0u) pad->thumb_lx = 0;
}

bool recomp_live_tv_filter_pad(uint32_t port, RecompInputGamepad *gamepad, uint64_t now_ms)
{
    recomp_live_tv_sync_backend();
    const uint32_t active_port = recomp_live_tv_guest_ready() ? recomp_game_active_pad() : 0u;
    if (port != active_port) return false;
    if (gamepad == NULL) {
        /* Pad disconnected: clear edge-detector & swallow latch so reconnecting
           while holding a button never loses its press. */
        tv_in.prev_buttons = 0u;
        tv_in.swallow_buttons = 0u;
        return false;
    }
    if (!recomp_live_tv_has_backend()) return false;
    recomp_live_tv_set_now_ms(now_ms);

    const uint32_t cur = pad_mask(gamepad);
    const uint32_t pressed = cur & ~tv_in.prev_buttons;
    tv_in.prev_buttons = cur;
    tv_in.swallow_buttons &= cur;

    const bool btn_a = (pressed & 0x00010000u) != 0u;
    const bool btn_b = (pressed & 0x00020000u) != 0u;
    const bool btn_x = (pressed & 0x00040000u) != 0u;
    const bool btn_lb = (pressed & 0x00200000u) != 0u; /* White / LB / Q */
    const bool btn_rb = (pressed & 0x00100000u) != 0u; /* Black / RB / W */
    const bool btn_back = (pressed & TV_BTN_BACK) != 0u;
    const bool btn_up = (pressed & TV_BTN_DPAD_UP) != 0u;
    const bool btn_down = (pressed & TV_BTN_DPAD_DOWN) != 0u;
    const bool btn_left = (pressed & TV_BTN_DPAD_LEFT) != 0u;
    const bool btn_right = (pressed & TV_BTN_DPAD_RIGHT) != 0u;

    RecompLiveTvUiSnapshot snap;
    recomp_live_tv_ui_snapshot(&snap);

    if (snap.mode == RECOMP_LIVE_TV_BROWSER) {
        int sel = snap.selected_row;
        if (snap.row_count > 0u) {
            const int n = (int)snap.row_count;
            if (btn_left) {
                sel = sel > 0 ? sel - 1 : n - 1;
                recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_right) {
                sel = (sel + 1) % n;
                recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_up) {
                if (n > 2) {
                    const int last = ((n - 1) & ~1) + (sel & 1);
                    sel = sel >= 2 ? sel - 2 : (last < n ? last : n - 1);
                } else {
                    sel = sel > 0 ? sel - 1 : n - 1;
                }
                recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_down) {
                sel = n > 2 ? (sel + 2 < n ? sel + 2 : (sel & 1)) : (sel + 1) % n;
                recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            }
            recomp_live_tv_set_selected_row(sel);
        }
        if (btn_a && snap.row_count > 0u && sel >= 0 && (uint32_t)sel < snap.row_count) {
            recomp_live_tv_play_ui_sfx(TV_SFX_CONFIRM);
            recomp_live_tv_watch_kid(snap.rows[sel].session.id.kid);
        } else if (btn_x) {
            recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            recomp_live_tv_refresh_list();
        } else if (btn_b) {
            recomp_live_tv_play_ui_sfx(TV_SFX_CANCEL);
            recomp_live_tv_close_browser();
        }
        tv_in.swallow_buttons |= cur;
        clear_gamepad(gamepad);
        return true;
    }

    if (snap.mode == RECOMP_LIVE_TV_WATCHING) {
        if (snap.offer_seconds != 0u) {
            if (btn_a) {
                recomp_live_tv_play_ui_sfx(TV_SFX_CONFIRM);
                recomp_live_tv_request_join();
            } else if (btn_b) {
                recomp_live_tv_play_ui_sfx(TV_SFX_CANCEL);
                recomp_live_tv_decline_offer();
            }
            tv_in.swallow_buttons |= cur;
            clear_gamepad(gamepad);
            return true;
        }
        bool handled = true;
        if (btn_back) {
            recomp_live_tv_toggle_overlay();
        } else if (btn_lb) {
            recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            recomp_live_tv_channel_step(-1);
        } else if (btn_rb) {
            recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);
            recomp_live_tv_channel_step(1);
        } else if (btn_a) {
            recomp_live_tv_play_ui_sfx(TV_SFX_CONFIRM);
            recomp_live_tv_request_join();
        } else if (btn_b) {
            recomp_live_tv_play_ui_sfx(TV_SFX_CANCEL);
            recomp_live_tv_leave_from_pad();
        } else {
            handled = false;
        }
        if (handled) {
            tv_in.swallow_buttons |= cur;
            clear_gamepad(gamepad);
            return true;
        }
        if (tv_in.swallow_buttons != 0u) {
            strip_swallowed_buttons(gamepad, tv_in.swallow_buttons);
            return true;
        }
        return false;
    }

    if (snap.mode == RECOMP_LIVE_TV_JOINING || snap.mode == RECOMP_LIVE_TV_STEPPING) {
        tv_in.swallow_buttons |= cur;
        clear_gamepad(gamepad);
        return true;
    }

    if (tv_in.swallow_buttons != 0u) {
        strip_swallowed_buttons(gamepad, tv_in.swallow_buttons);
        if (snap.mode == RECOMP_LIVE_TV_IDLE) return false;
    }

    if (snap.mode == RECOMP_LIVE_TV_IDLE && btn_rb && recomp_live_tv_guest_ready()) {
        RecompGameLiveScreen screen;
        recomp_game_live_screen(&screen);
        /* RB / Black is a normal fighting/macro button in matches; never intercept
           it while in mode 5 / a fight / active rollback or while a Live overlay menu is open. */
        if (screen.live_overlay >= 0 || screen.game_mode == 5u || screen.match_role >= 2u ||
            recomp_live_rollback_active() || recomp_game_in_fight() || recomp_game_round_live())
            return false;
        const bool menu_ok = !recomp_live_tv_real_kid_active() && screen.session_players == 0u;
        bool handled = false;
        if (menu_ok && screen.live_page == TV_PAGE_MAIN_MENU) {
            recomp_live_tv_open_browser();
            handled = true;
        } else if (menu_ok && screen.live_page == TV_PAGE_SEARCH_RESULTS && tv_in.search_substate == 3 &&
            tv_in.search_cursor >= 0 && tv_in.search_cursor < tv_in.search_count) {
            const uint32_t rec_addr = TV_SEARCH_RECORDS + (uint32_t)tv_in.search_cursor * TV_SEARCH_RECORD_BYTES;
            uint8_t kid[8];
            memcpy(kid, recomp_memory(rec_addr + 0x04u, 8u), 8u);
            if (!kid_zero(kid)) {
                recomp_live_tv_watch_kid(kid);
                handled = true;
            }
        } else if (menu_ok && screen.live_page == TV_PAGE_FRIEND_LIST) {
            RecompLiveFriend f;
            if (recomp_live_tv_highlighted_friend(tv_in.friend_cursor, &f)) {
                recomp_live_tv_watch_kid(f.session_kid);
                handled = true;
            }
        } else if (recomp_live_tv_real_kid_active() && !recomp_game_live_is_host() &&
            recomp_live_tv_can_step_back_now()) {
            handled = recomp_live_tv_request_step_back();
        }
        if (handled) {
            tv_in.swallow_buttons |= cur;
            clear_gamepad(gamepad);
        }
        return handled;
    }
    return false;
}

/* ---- Guest hooks (search & friend-list cursor capture) ----------------- */

extern void sub_002AF610(void); /* live_search_results_update */
extern void sub_002AFC30(void); /* live_friend_list_update */

static void tv_search_results_update(void)
{
    const uint32_t ctx = kernel_arg(1u);
    sub_002AF610();
    if (ctx != 0u && recomp_live_tv_guest_ready()) {
        tv_in.search_substate = (int)*recomp_memory_u32(ctx + 0x124u);
        tv_in.search_cursor = (int)*recomp_memory_u32(ctx + 0x128u);
        tv_in.search_count = (int)*recomp_memory_u32(ctx + 0x12cu);
    }
}

static void tv_friend_list_update(void)
{
    const uint32_t ctx = kernel_arg(1u);
    sub_002AFC30();
    if (ctx != 0u && recomp_live_tv_guest_ready()) {
        tv_in.friend_cursor = (int)*recomp_memory_u32(ctx + 0x264u);
        tv_in.friend_count = (int)*recomp_memory_u32(ctx + 0x268u);
    }
}

RecompFunction recomp_live_tv_lookup(uint32_t guest_address)
{
    if (recomp_live_backend() == NULL) return NULL;
    switch (guest_address) {
    case 0x002af610u: return tv_search_results_update;
    case 0x002afc30u: return tv_friend_list_update;
    default: return NULL;
    }
}
