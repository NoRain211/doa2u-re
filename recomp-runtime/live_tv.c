/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv.h"

#include "game_state.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "live_transport.h"
#include "live_tv_shadow.h"
#include "netplay_wire.h"

#include <stdio.h>
#include <string.h>

enum {
    TV_LOBBY_STATE_MS = 2000u,
    TV_LIST_REFRESH_MS = 4000u,
    TV_NOTICE_MS = 4500u,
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
    TV_SFX_MOVE = 0x23u,
    TV_SFX_CONFIRM = 0x24u,
    TV_SFX_CANCEL = 0x29u,
    TV_GAME_SFX_PLAY_EX = 0x000fe450u,
};

static struct {
    const RecompLiveBackend *backend;
    RecompLiveTvMode mode;
    uint64_t now_ms;

    /* Browser list. */
    RecompLiveTvRow rows[RECOMP_LIVE_MAX_RESULTS];
    uint32_t row_count;
    int selected_row;
    RecompLiveRequest list_req;
    uint64_t list_ms;

    /* Active watch / shadow host state. */
    uint8_t watch_kid[8];
    RecompLiveSession watch_session;
    bool has_watch_session;
    RecompLiveTvState watch_state;
    bool has_watch_state;
    RecompLiveRequest watch_req;
    uint8_t watch_action_pending;
    uint8_t watch_viewers;
    uint8_t watch_max;
    uint8_t waitlist_pos;
    uint8_t offer_seconds;
    uint64_t offer_deadline_ms;
    bool overlay_hidden;
    bool native_ui;
    bool join_after_match;
    bool real_join_enter_lobby;
    bool reopen_browser_on_main_menu;
    bool shadow_joined;
    bool shadow_join_pending;
    bool shadow_want_first_frame;
    uint32_t shadow_closing_ina; /* non-zero while DOA2U tears down a shadow lobby */
    uint32_t shadow_msg08_seq;
    uint8_t cached_header[RECOMP_LIVE_TV_MAX_PAYLOAD];
    uint16_t cached_header_size;

    /* Real-lobby join / step-back transitions. */
    RecompLiveRequest join_find_req;
    RecompLiveSession join_session;
    bool join_ready;
    uint8_t step_back_kid[8];
    bool step_back_after_match;

    /* Publisher state (when playing in a real lobby). */
    uint8_t real_kid[8];
    uint8_t lobby_viewers;
    uint64_t lobby_publisher_xuid;
    uint64_t last_lobby_state_ms;
    uint32_t last_lobby_hash;
    bool header_published;
    uint32_t header_published_seq;

    /* Menu context snapshots captured by page update hooks. */
    int search_cursor;
    int search_count;
    int search_substate;
    int friend_cursor;
    int friend_count;

    /* Transient status toast shown in the overlay. */
    char notice[96];
    uint64_t notice_until_ms;

    /* Input edge detection and held-button swallow latch so closing an overlay
       never leaks the remaining held frames of A/B to DOA2U. */
    uint32_t prev_buttons;
    uint32_t swallow_buttons;
} tv;

static bool kid_zero(const uint8_t kid[8])
{
    for (unsigned i = 0u; i < 8u; ++i)
        if (kid[i] != 0u) return false;
    return true;
}

static void sync_backend(void)
{
    const RecompLiveBackend *cur = recomp_live_backend();
    if (cur != tv.backend) recomp_live_tv_attach_backend(cur);
}

static void tv_set_notice(const char *message)
{
    if (message == NULL) {
        tv.notice[0] = '\0';
        tv.notice_until_ms = 0u;
        return;
    }
    snprintf(tv.notice, sizeof tv.notice, "%s", message);
    tv.notice_until_ms = tv.now_ms + TV_NOTICE_MS;
}

static void local_user_or_zero(RecompLiveUser *out)
{
    memset(out, 0, sizeof *out);
    if (tv.backend != NULL && tv.backend->local_user != NULL)
        tv.backend->local_user(tv.backend->self, out);
}

static uint32_t shadow_host_ina(void)
{
    return recomp_live_tv_shadow_host_ina();
}

static uint64_t shadow_slot0_xuid(void)
{
    RecompLiveUser me;
    local_user_or_zero(&me);
    return recomp_live_tv_shadow_slot0_xuid(tv.has_watch_state ? &tv.watch_state : NULL, &me);
}

static void play_ui_sfx(uint32_t sfx_id)
{
    if (!tv.native_ui || !recomp_live_tv_guest_ready()) return;
    const uint32_t args[2] = {sfx_id, 0u};
    kernel_call_guest(TV_GAME_SFX_PLAY_EX, args, 2u);
}

static bool guest_on_lobby_page(void)
{
    if (!recomp_live_tv_guest_ready()) return false;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    return screen.live_page == TV_PAGE_SESSION_LOBBY;
}

static void close_shadow_session(void)
{
    if (!tv.shadow_joined && !guest_on_lobby_page()) return;
    const uint32_t old_ina = shadow_host_ina();
    if (tv.shadow_joined) {
        if ((tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u) ||
            (recomp_live_tv_guest_ready() && recomp_game_round_live())) {
            uint8_t end_rec[0x19];
            const uint16_t end_sz = recomp_live_tv_build_msg10_end(end_rec);
            uint8_t pkt[3u + 0x19u];
            const size_t n16 = recomp_live_tv_wrap_msg10(pkt, sizeof pkt, end_rec, end_sz,
                shadow_slot0_xuid(), false);
            if (n16 != 0u) recomp_live_transport_inject_guest(old_ina, pkt, n16);
            uint8_t role_pkt[20];
            const size_t n8 = recomp_live_tv_build_msg08_role(role_pkt, sizeof role_pkt, 4u,
                shadow_slot0_xuid(), TV_MATCH_ROLE_LOBBY, ++tv.shadow_msg08_seq);
            if (n8 != 0u) recomp_live_transport_inject_guest(old_ina, role_pkt, n8);
        }
        tv.shadow_joined = false;
    }
    tv.shadow_closing_ina = old_ina;
    recomp_live_tv_leave_guest_session();
}

static void release_req(RecompLiveRequest *req)
{
    if (*req != 0u && tv.backend != NULL && tv.backend->release != NULL)
        tv.backend->release(tv.backend->self, *req);
    *req = 0u;
}

static void clear_waitlist_offer(void)
{
    tv.waitlist_pos = 0u;
    tv.offer_seconds = 0u;
    tv.offer_deadline_ms = 0u;
}

static bool highlighted_spectating_friend(RecompLiveFriend *out)
{
    if (tv.backend == NULL || tv.backend->friends == NULL) return false;
    if (tv.friend_cursor < 0 || tv.friend_cursor >= tv.friend_count) return false;
    RecompLiveFriend friends[RECOMP_LIVE_MAX_FRIENDS];
    const uint32_t fcount = tv.backend->friends(tv.backend->self, friends, RECOMP_LIVE_MAX_FRIENDS);
    if ((uint32_t)tv.friend_cursor >= fcount) return false;
    const RecompLiveFriend *f = &friends[tv.friend_cursor];
    if ((f->flags & RECOMP_LIVE_FRIEND_SPECTATING) == 0u || kid_zero(f->session_kid)) return false;
    if (out != NULL) *out = *f;
    return true;
}

static bool send_tv_watch(const uint8_t kid[8], uint8_t action)
{
    if (tv.backend == NULL || tv.backend->tv_watch == NULL) return false;
    release_req(&tv.watch_req);
    tv.watch_action_pending = action;
    tv.watch_req = tv.backend->tv_watch(tv.backend->self, kid, action);
    return tv.watch_req != 0u;
}

static const RecompLiveTvRow *find_row_by_kid(const uint8_t kid[8])
{
    for (uint32_t i = 0u; i < tv.row_count; ++i)
        if (memcmp(tv.rows[i].session.id.kid, kid, 8u) == 0) return &tv.rows[i];
    return NULL;
}

static bool watched_lobby_open_now(void)
{
    if (tv.has_watch_state) return tv.watch_state.public_open > 0u;
    const RecompLiveTvRow *row = find_row_by_kid(tv.watch_kid);
    if (row != NULL)
        return row->session.slots[1] > 0u && (row->flags & RECOMP_LIVE_TV_FLAG_RESERVED) == 0u;
    return tv.has_watch_session && tv.watch_session.slots[1] > 0u;
}

/* ---- Shadow host injection & interceptor ------------------------------- */

static void shadow_inject_type2(void)
{
    RecompLiveUser me;
    local_user_or_zero(&me);
    uint8_t buf[0x39u + RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES];
    const size_t n = recomp_live_tv_build_type2(buf, sizeof buf, tv.has_watch_state ? &tv.watch_state : NULL, &me);
    if (n != 0u) {
        recomp_live_transport_inject_guest(shadow_host_ina(), buf, n);
        tv.shadow_joined = true;
    }
}

static void shadow_inject_type10_and_settings(void)
{
    if (!tv.shadow_joined || !tv.has_watch_state) return;
    RecompLiveUser me;
    local_user_or_zero(&me);
    uint8_t settings_pkt[3u + TV_SETTINGS_BYTES];
    const size_t ns = recomp_live_tv_build_type14(settings_pkt, sizeof settings_pkt, &tv.watch_state);
    if (ns != 0u) recomp_live_transport_inject_guest(shadow_host_ina(), settings_pkt, ns);

    uint8_t roster_pkt[8u + RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES];
    const size_t nr = recomp_live_tv_build_type10(roster_pkt, sizeof roster_pkt, &tv.watch_state, &me);
    if (nr != 0u) recomp_live_transport_inject_guest(shadow_host_ina(), roster_pkt, nr);
}

static void shadow_inject_role(uint32_t match_role, uint8_t subtype)
{
    uint8_t buf[20];
    const size_t n = recomp_live_tv_build_msg08_role(buf, sizeof buf, subtype,
        shadow_slot0_xuid(), match_role, ++tv.shadow_msg08_seq);
    if (n != 0u) recomp_live_transport_inject_guest(shadow_host_ina(), buf, n);
}

static void shadow_inject_msg10(const uint8_t *record, uint16_t size, bool first)
{
    if (record == NULL || size < 0x18u) return;
    uint8_t buf[3u + RECOMP_LIVE_TV_MAX_PAYLOAD];
    const size_t n = recomp_live_tv_wrap_msg10(buf, sizeof buf, record, size, shadow_slot0_xuid(), first);
    if (n != 0u) recomp_live_transport_inject_guest(shadow_host_ina(), buf, n);
}

/* Intercepts outgoing guest datagrams while slotless spectating OR addressed
   to the dedicated 10.254.254.x shadow subnet so no shadow packet or heartbeat
   ever leaks to a real host or triggers matchmaker peer introduction. */
static bool tv_guest_send_interceptor(uint32_t virtual_ina, const uint8_t *data, size_t size)
{
    if (recomp_live_tv_is_shadow_ina(virtual_ina)) {
        if (tv.mode != RECOMP_LIVE_TV_WATCHING) return true;
    } else if (tv.shadow_closing_ina != 0u && virtual_ina == tv.shadow_closing_ina) {
        return true;
    } else if (tv.mode != RECOMP_LIVE_TV_WATCHING) {
        return false;
    }
    if (data == NULL || size < 3u) return true;
    const uint8_t type = data[2];
    if (type == 0u || type == 1u) {
        shadow_inject_type2();
        if (tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u)
            shadow_inject_role(TV_MATCH_ROLE_FIGHT, 2u);
        return true;
    }
    if (type == 5u) {
        /* Answer DOA2U's peer heartbeat so the shadow lobby never times out. */
        static const uint8_t pong[3] = {1u, 0u, 5u};
        recomp_live_transport_inject_guest(virtual_ina, pong, sizeof pong);
        return true;
    }
    if (type == 8u && size >= 4u) {
        if (data[3] == 3u) {
            const uint32_t role = (tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u)
                ? TV_MATCH_ROLE_FIGHT : TV_MATCH_ROLE_LOBBY;
            shadow_inject_role(role, 2u);
        }
        return true;
    }
    if (type == 16u && size >= 3u + 0x18u) {
        const uint32_t subtype = get32(data + 3u + 0x10u) & 0x7fffffffu;
        if (subtype == 0u) shadow_inject_msg10(tv.cached_header, tv.cached_header_size, false);
        else if (subtype == 1u) tv.shadow_want_first_frame = true;
        return true;
    }
    return true;
}

/* ---- Backend push callbacks -------------------------------------------- */

static void on_tv_state(const RecompLiveTvState *state, void *user)
{
    (void)user;
    if (state == NULL || tv.mode != RECOMP_LIVE_TV_WATCHING) return;
    if (memcmp(state->kid, tv.watch_kid, 8u) != 0) return;
    const bool was_fighting = tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
    const bool now_fighting = (state->flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
    tv.watch_state = *state;
    tv.has_watch_state = true;
    if (!tv.has_watch_session && state->player_count > 0u) {
        memset(&tv.watch_session, 0, sizeof tv.watch_session);
        memcpy(tv.watch_session.id.kid, state->kid, 8u);
        tv.watch_session.host.xuid = state->players[0].xuid;
        tv.watch_session.host.address.virtual_ina = state->players[0].virtual_ina;
        tv.watch_session.host.address.port = 1000u;
        snprintf(tv.watch_session.host.gamertag, sizeof tv.watch_session.host.gamertag,
            "%s", state->players[0].gamertag);
        tv.watch_session.slots[0] = state->player_count;
        tv.watch_session.slots[1] = state->public_open;
        tv.has_watch_session = true;
    }
    tv.watch_viewers = state->spectator_count;
    tv.waitlist_pos = state->waitlist_pos;
    if (state->offer_seconds != 0u && tv.offer_seconds == 0u) {
        tv.offer_seconds = state->offer_seconds;
        tv.offer_deadline_ms = tv.now_ms + (uint64_t)state->offer_seconds * 1000u;
    }
    if (!now_fighting) tv.cached_header_size = 0u;
    if (tv.shadow_joined) {
        shadow_inject_type10_and_settings();
        if (was_fighting != now_fighting)
            shadow_inject_role(now_fighting ? TV_MATCH_ROLE_FIGHT : TV_MATCH_ROLE_LOBBY, 4u);
    }
    if (was_fighting && !now_fighting && tv.join_after_match) {
        tv.join_after_match = false;
        recomp_live_tv_request_join();
    }
}

static void on_tv_frame(const RecompLiveTvFrame *frame, void *user)
{
    (void)user;
    if (frame == NULL || tv.mode != RECOMP_LIVE_TV_WATCHING) return;
    if (memcmp(frame->kid, tv.watch_kid, 8u) != 0) return;
    if (frame->size < 0x18u || frame->size > RECOMP_LIVE_TV_MAX_PAYLOAD) return;

    if (frame->stream_kind == RECOMP_LIVE_TV_STREAM_HEADER) {
        memcpy(tv.cached_header, frame->data, frame->size);
        tv.cached_header_size = frame->size;
        if (tv.shadow_joined) shadow_inject_msg10(tv.cached_header, tv.cached_header_size, false);
        return;
    }
    if (frame->stream_kind == RECOMP_LIVE_TV_STREAM_END) {
        tv.cached_header_size = 0u;
        tv.watch_state.flags &= (uint8_t)~RECOMP_LIVE_TV_FLAG_IN_FIGHT;
        if (tv.shadow_joined) {
            shadow_inject_msg10(frame->data, frame->size, false);
            shadow_inject_role(TV_MATCH_ROLE_LOBBY, 4u);
        }
        if (tv.join_after_match) {
            tv.join_after_match = false;
            recomp_live_tv_request_join();
        }
        return;
    }
    if (frame->stream_kind == RECOMP_LIVE_TV_STREAM_FRAME && tv.shadow_joined) {
        const bool first = tv.shadow_want_first_frame || (frame->flags & RECOMP_LIVE_TV_FRAME_FIRST) != 0u;
        tv.shadow_want_first_frame = false;
        if (recomp_live_tv_guest_ready()) *recomp_memory_u32(TV_MATCH_SEQ) = get32(frame->data + 8u);
        shadow_inject_msg10(frame->data, frame->size, first);
    }
}

static void on_tv_notify(const RecompLiveTvNotify *notify, void *user)
{
    (void)user;
    if (notify == NULL) return;
    const bool watching_this = tv.mode == RECOMP_LIVE_TV_WATCHING && memcmp(notify->kid, tv.watch_kid, 8u) == 0;
    switch (notify->event) {
    case RECOMP_LIVE_TV_EVENT_VIEWERS:
        if (watching_this) {
            tv.watch_viewers = notify->value;
        } else if (!kid_zero(tv.real_kid) && memcmp(notify->kid, tv.real_kid, 8u) == 0) {
            const bool became_watched = tv.lobby_viewers == 0u && notify->value > 0u;
            tv.lobby_viewers = notify->value;
            tv.lobby_publisher_xuid = notify->xuid;
            if (became_watched) tv.header_published = false;
        }
        break;
    case RECOMP_LIVE_TV_EVENT_CLOSED:
        if (watching_this) {
            const bool on_lobby = guest_on_lobby_page();
            close_shadow_session();
            clear_waitlist_offer();
            tv.join_after_match = false;
            tv_set_notice("Host closed lobby");
            if (on_lobby) {
                tv.mode = RECOMP_LIVE_TV_IDLE;
                tv.reopen_browser_on_main_menu = true;
            } else {
                recomp_live_tv_open_browser();
            }
        }
        break;
    case RECOMP_LIVE_TV_EVENT_SLOT_OFFER:
        if (watching_this) {
            tv.offer_seconds = notify->value != 0u ? notify->value : 10u;
            tv.offer_deadline_ms = tv.now_ms + (uint64_t)tv.offer_seconds * 1000u;
            tv.waitlist_pos = 1u;
            tv.overlay_hidden = false;
        }
        break;
    case RECOMP_LIVE_TV_EVENT_OFFER_EXPIRED:
        if (watching_this) {
            clear_waitlist_offer();
            tv_set_notice("Slot offer expired");
        }
        break;
    default:
        break;
    }
}

/* ---- Publisher side (real lobby) --------------------------------------- */

static uint32_t hash_tv_state(const RecompLiveTvState *st)
{
    uint32_t h = 2166136261u;
    const uint8_t *bytes = (const uint8_t *)st;
    for (size_t i = 0u; i < sizeof *st; ++i) h = (h ^ bytes[i]) * 16777619u;
    return h;
}

static void publish_msg10_header_if_needed(void)
{
    if (!recomp_live_tv_should_publish() || tv.backend == NULL || tv.backend->tv_publish == NULL) return;
    uint8_t rec[0x24];
    uint32_t seq = 0u;
    const uint16_t rec_size = recomp_live_tv_build_msg10_header(rec, &seq);
    if (rec_size == 0u || (tv.header_published && tv.header_published_seq == seq)) return;
    tv.backend->tv_publish(tv.backend->self, tv.real_kid, RECOMP_LIVE_TV_STREAM_HEADER, rec, rec_size);
    tv.header_published = true;
    tv.header_published_seq = seq;
}

void recomp_live_tv_on_msg10_record(const uint8_t *record, uint32_t record_size)
{
    if (record == NULL || record_size < 0x18u || record_size > RECOMP_LIVE_TV_MAX_PAYLOAD) return;
    if (recomp_live_rollback_active() && recomp_live_rollback_hidden()) return;
    if (!recomp_live_tv_should_publish() || tv.backend == NULL || tv.backend->tv_publish == NULL) return;
    publish_msg10_header_if_needed();
    tv.backend->tv_publish(tv.backend->self, tv.real_kid, RECOMP_LIVE_TV_STREAM_FRAME, record, (uint16_t)record_size);
}

void recomp_live_tv_on_msg10_end(void)
{
    if (recomp_live_rollback_active() && recomp_live_rollback_hidden()) return;
    tv.header_published = false;
    if (!recomp_live_tv_should_publish() || tv.backend == NULL || tv.backend->tv_publish == NULL) return;
    uint8_t rec[0x19];
    const uint16_t rec_size = recomp_live_tv_build_msg10_end(rec);
    tv.backend->tv_publish(tv.backend->self, tv.real_kid, RECOMP_LIVE_TV_STREAM_END, rec, rec_size);
}

/* ---- Public lifecycle & control API ------------------------------------ */

void recomp_live_tv_reset(void)
{
    const RecompLiveBackend *backend = tv.backend;
    const bool native_ui = tv.native_ui;
    memset(&tv, 0, sizeof tv);
    tv.backend = backend;
    tv.native_ui = native_ui;
    recomp_live_transport_set_guest_send_interceptor(backend != NULL ? tv_guest_send_interceptor : NULL);
    RecompOverlayText empty;
    recomp_overlay_clear(&empty);
    recomp_overlay_publish(RECOMP_OVERLAY_SPECTATOR, &empty);
}

void recomp_live_tv_set_native_ui(bool enabled)
{
    tv.native_ui = enabled;
}

void recomp_live_tv_ui_snapshot(RecompLiveTvUiSnapshot *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    out->mode = tv.mode;
    out->rows = tv.rows;
    out->row_count = tv.row_count;
    out->selected_row = tv.selected_row;
    out->list_loading = tv.list_req != 0u;
    out->in_fight = tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
    out->open_now = watched_lobby_open_now();
    out->join_after_match = tv.join_after_match;
    out->overlay_hidden = tv.overlay_hidden;
    out->watch_viewers = tv.watch_viewers;
    out->watch_max = tv.watch_max != 0u ? tv.watch_max : 16u;
    out->waitlist_pos = tv.waitlist_pos;
    out->offer_seconds = tv.offer_seconds;
    if (tv.has_watch_session)
        snprintf(out->host_name, sizeof out->host_name, "%s", tv.watch_session.host.gamertag);
    else if (tv.has_watch_state && tv.watch_state.player_count > 0u)
        snprintf(out->host_name, sizeof out->host_name, "%s", tv.watch_state.players[0].gamertag);
    if (tv.has_watch_state) {
        for (uint8_t i = 0u; i < tv.watch_state.player_count && i < RECOMP_LIVE_TV_MAX_PLAYERS; ++i) {
            if (tv.watch_state.fighter0_xuid != 0u && tv.watch_state.players[i].xuid == tv.watch_state.fighter0_xuid)
                snprintf(out->fighter0, sizeof out->fighter0, "%s", tv.watch_state.players[i].gamertag);
            else if (tv.watch_state.fighter1_xuid != 0u && tv.watch_state.players[i].xuid == tv.watch_state.fighter1_xuid)
                snprintf(out->fighter1, sizeof out->fighter1, "%s", tv.watch_state.players[i].gamertag);
        }
    }
    if (tv.notice[0] != '\0' && tv.now_ms < tv.notice_until_ms) {
        snprintf(out->notice, sizeof out->notice, "%s", tv.notice);
        out->show_notice = true;
    }
}

void recomp_live_tv_attach_backend(const RecompLiveBackend *backend)
{
    recomp_live_tv_reset();
    tv.backend = backend;
    if (backend != NULL && backend->tv_set_callbacks != NULL) {
        const RecompLiveTvCallbacks cbs = {on_tv_state, on_tv_frame, on_tv_notify, NULL};
        backend->tv_set_callbacks(backend->self, &cbs);
    }
    recomp_live_transport_set_guest_send_interceptor(backend != NULL ? tv_guest_send_interceptor : NULL);
}

bool recomp_live_tv_spectating(void) { return tv.mode == RECOMP_LIVE_TV_WATCHING; }
RecompLiveTvMode recomp_live_tv_mode(void) { return tv.mode; }

uint8_t recomp_live_tv_viewer_count(void)
{
    return tv.mode == RECOMP_LIVE_TV_WATCHING ? tv.watch_viewers : tv.lobby_viewers;
}

bool recomp_live_tv_should_publish(void)
{
    if (tv.mode != RECOMP_LIVE_TV_IDLE || tv.lobby_viewers == 0u || kid_zero(tv.real_kid)) return false;
    if (tv.lobby_publisher_xuid == 0u) return true;
    RecompLiveUser me;
    if (tv.backend != NULL && tv.backend->local_user != NULL && tv.backend->local_user(tv.backend->self, &me))
        return me.xuid == tv.lobby_publisher_xuid;
    return false;
}

static void start_list_request(void)
{
    if (tv.backend == NULL || tv.backend->tv_list == NULL) return;
    release_req(&tv.list_req);
    tv.list_req = tv.backend->tv_list(tv.backend->self);
    tv.list_ms = tv.now_ms;
}

void recomp_live_tv_open_browser(void)
{
    sync_backend();
    tv.reopen_browser_on_main_menu = false;
    tv.mode = RECOMP_LIVE_TV_BROWSER;
    tv.overlay_hidden = false;
    tv.swallow_buttons |= tv.prev_buttons;
    start_list_request();
}

void recomp_live_tv_close_browser(void)
{
    if (tv.mode == RECOMP_LIVE_TV_BROWSER) tv.mode = RECOMP_LIVE_TV_IDLE;
}

bool recomp_live_tv_watch_kid(const uint8_t kid[8])
{
    sync_backend();
    if (kid == NULL || kid_zero(kid) || tv.backend == NULL || tv.backend->tv_watch == NULL) return false;
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && memcmp(tv.watch_kid, kid, 8u) != 0) close_shadow_session();
    memcpy(tv.watch_kid, kid, 8u);
    const RecompLiveTvRow *row = find_row_by_kid(kid);
    if (row != NULL) {
        tv.watch_session = row->session;
        tv.has_watch_session = true;
        tv.watch_viewers = row->spectator_count;
        tv.watch_max = row->spectator_max != 0u ? row->spectator_max : 16u;
    } else {
        memset(&tv.watch_session, 0, sizeof tv.watch_session);
        memcpy(tv.watch_session.id.kid, kid, 8u);
        tv.has_watch_session = false;
        tv.watch_max = 16u;
    }
    memset(&tv.watch_state, 0, sizeof tv.watch_state);
    tv.has_watch_state = false;
    tv.cached_header_size = 0u;
    tv.shadow_want_first_frame = true;
    tv.join_after_match = false;
    tv.reopen_browser_on_main_menu = false;
    clear_waitlist_offer();
    tv.overlay_hidden = false;
    tv.mode = RECOMP_LIVE_TV_WATCHING;
    tv.shadow_join_pending = true;
    return send_tv_watch(kid, RECOMP_LIVE_TV_ACTION_WATCH);
}

void recomp_live_tv_leave(void)
{
    if (tv.mode == RECOMP_LIVE_TV_IDLE) return;
    if (tv.mode == RECOMP_LIVE_TV_BROWSER) {
        tv.mode = RECOMP_LIVE_TV_IDLE;
        return;
    }
    close_shadow_session();
    send_tv_watch(tv.watch_kid, RECOMP_LIVE_TV_ACTION_LEAVE);
    tv.mode = RECOMP_LIVE_TV_IDLE;
    tv.shadow_join_pending = false;
    tv.join_after_match = false;
    clear_waitlist_offer();
}

static bool begin_real_join(uint8_t watch_action)
{
    close_shadow_session();
    send_tv_watch(tv.watch_kid, watch_action);
    tv.mode = RECOMP_LIVE_TV_JOINING;
    tv.join_after_match = false;
    tv.reopen_browser_on_main_menu = false;
    clear_waitlist_offer();
    tv.join_ready = false;
    release_req(&tv.join_find_req);
    if (tv.backend->find != NULL) tv.join_find_req = tv.backend->find(tv.backend->self, tv.watch_kid);
    tv_set_notice("Joining lobby...");
    return true;
}

bool recomp_live_tv_request_join(void)
{
    if (tv.mode != RECOMP_LIVE_TV_WATCHING || tv.backend == NULL || tv.backend->tv_watch == NULL) return false;
    if (tv.offer_seconds != 0u) return begin_real_join(RECOMP_LIVE_TV_ACTION_WAITLIST_ACCEPT);
    const bool in_fight = tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
    if (in_fight) {
        tv.join_after_match = !tv.join_after_match;
        tv_set_notice(tv.join_after_match ? "Will join when match returns to lobby"
                                          : "Cancelled join after match");
        return true;
    }
    if (watched_lobby_open_now()) return begin_real_join(RECOMP_LIVE_TV_ACTION_LEAVE);
    const uint8_t act = tv.waitlist_pos != 0u ? RECOMP_LIVE_TV_ACTION_WAITLIST_LEAVE : RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN;
    send_tv_watch(tv.watch_kid, act);
    tv_set_notice(act == RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN ? "Joined slot waitlist" : "Left slot waitlist");
    return true;
}

bool recomp_live_tv_request_step_back(void)
{
    if (tv.mode != RECOMP_LIVE_TV_IDLE || !recomp_live_tv_guest_ready()) return false;
    if (kid_zero(tv.real_kid) || recomp_game_live_is_host()) return false;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    if (screen.match_role == TV_MATCH_ROLE_FIGHT || recomp_game_round_live()) {
        tv.step_back_after_match = !tv.step_back_after_match;
        tv_set_notice(tv.step_back_after_match ? "Will step back to spectate after match"
                                               : "Cancelled spectate after match");
        return true;
    }
    memcpy(tv.step_back_kid, tv.real_kid, 8u);
    tv.step_back_after_match = false;
    tv.mode = RECOMP_LIVE_TV_STEPPING;
    recomp_live_tv_send_real_leave();
    tv_set_notice("Stepping back to spectate...");
    return true;
}

void recomp_live_tv_channel_step(int delta)
{
    if (tv.mode != RECOMP_LIVE_TV_WATCHING || tv.row_count < 2u || delta == 0) return;
    int idx = -1;
    for (uint32_t i = 0u; i < tv.row_count; ++i)
        if (memcmp(tv.rows[i].session.id.kid, tv.watch_kid, 8u) == 0) { idx = (int)i; break; }
    int next = idx < 0 ? 0 : (idx + delta) % (int)tv.row_count;
    if (next < 0) next += (int)tv.row_count;
    recomp_live_tv_watch_kid(tv.rows[next].session.id.kid);
}

void recomp_live_tv_toggle_overlay(void)
{
    if (tv.mode == RECOMP_LIVE_TV_WATCHING) tv.overlay_hidden = !tv.overlay_hidden;
}

/* ---- Per-frame pump & overlay formatting ------------------------------- */

static void poll_requests(void)
{
    if (tv.backend == NULL || tv.backend->poll == NULL) return;
    uint32_t hr = 0u;

    if (tv.list_req != 0u) {
        const RecompLiveStatus st = tv.backend->poll(tv.backend->self, tv.list_req, &hr);
        if (st != RECOMP_LIVE_PENDING) {
            if (st == RECOMP_LIVE_DONE && tv.backend->tv_rows != NULL) {
                tv.row_count = tv.backend->tv_rows(tv.backend->self, tv.list_req, tv.rows, RECOMP_LIVE_MAX_RESULTS);
                if (tv.selected_row >= (int)tv.row_count) tv.selected_row = tv.row_count > 0u ? (int)tv.row_count - 1 : 0;
            }
            release_req(&tv.list_req);
        }
    }

    if (tv.watch_req != 0u) {
        const RecompLiveStatus st = tv.backend->poll(tv.backend->self, tv.watch_req, &hr);
        if (st != RECOMP_LIVE_PENDING) {
            RecompLiveTvStatus status;
            memset(&status, 0, sizeof status);
            const bool got = st == RECOMP_LIVE_DONE && tv.backend->tv_status != NULL &&
                tv.backend->tv_status(tv.backend->self, tv.watch_req, &status);
            const uint8_t action = tv.watch_action_pending;
            release_req(&tv.watch_req);
            if (action == RECOMP_LIVE_TV_ACTION_WATCH) {
                if (got) {
                    tv.watch_viewers = status.spectator_count;
                    tv.watch_max = status.spectator_max != 0u ? status.spectator_max : 16u;
                    tv.waitlist_pos = status.waitlist_pos;
                    tv.offer_seconds = status.offer_seconds;
                } else if (tv.mode == RECOMP_LIVE_TV_WATCHING) {
                    tv.mode = RECOMP_LIVE_TV_BROWSER;
                    tv.shadow_join_pending = false;
                    tv_set_notice((status.flags & RECOMP_LIVE_TV_STATUS_CLOSED) != 0u
                        ? "Lobby closed" : "Could not spectate lobby (full or unavailable)");
                }
            } else if (got && tv.mode == RECOMP_LIVE_TV_WATCHING) {
                tv.watch_viewers = status.spectator_count;
                tv.waitlist_pos = status.waitlist_pos;
                tv.offer_seconds = status.offer_seconds;
                if (status.offer_seconds != 0u)
                    tv.offer_deadline_ms = tv.now_ms + (uint64_t)status.offer_seconds * 1000u;
            }
        }
    }

    if (tv.join_find_req != 0u) {
        const RecompLiveStatus st = tv.backend->poll(tv.backend->self, tv.join_find_req, &hr);
        if (st != RECOMP_LIVE_PENDING) {
            if (st == RECOMP_LIVE_DONE && tv.backend->results != NULL) {
                RecompLiveSession found;
                if (tv.backend->results(tv.backend->self, tv.join_find_req, &found, 1u) == 1u) {
                    tv.join_session = found;
                    tv.join_ready = true;
                }
            }
            if (!tv.join_ready && tv.mode == RECOMP_LIVE_TV_JOINING) {
                tv.mode = RECOMP_LIVE_TV_BROWSER;
                tv_set_notice("Lobby no longer available");
            }
            release_req(&tv.join_find_req);
        }
    }
}

static void tick_real_lobby_host(uint64_t now_ms)
{
    if (tv.mode != RECOMP_LIVE_TV_IDLE || !recomp_live_tv_guest_ready() || tv.backend == NULL) return;
    const uint32_t count = *recomp_memory_u32(TV_SESSION_PLAYER_COUNT);
    uint8_t cur_kid[8];
    memcpy(cur_kid, recomp_memory(TV_ONLINE_SESSION_KEY, 8u), 8u);
    if (count == 0u || kid_zero(cur_kid)) {
        memset(cur_kid, 0, sizeof cur_kid);
    }
    if (memcmp(tv.real_kid, cur_kid, 8u) != 0) {
        memcpy(tv.real_kid, cur_kid, 8u);
        tv.lobby_viewers = 0u;
        tv.lobby_publisher_xuid = 0u;
        tv.header_published = false;
        tv.step_back_after_match = false;
        tv.last_lobby_hash = 0u;
        tv.last_lobby_state_ms = 0u;
    }
    if (kid_zero(tv.real_kid)) return;

    if (tv.step_back_after_match && !recomp_game_live_is_host()) {
        RecompGameLiveScreen screen;
        recomp_game_live_screen(&screen);
        if (screen.live_page == TV_PAGE_SESSION_LOBBY && screen.match_role != TV_MATCH_ROLE_FIGHT &&
            !recomp_game_round_live()) {
            recomp_live_tv_request_step_back();
            return;
        }
    }

    if (!recomp_game_live_is_host() || tv.backend->tv_lobby_state == NULL) return;
    RecompLiveTvState st;
    recomp_live_tv_read_lobby_state(&st);
    const uint32_t h = hash_tv_state(&st);
    if (h != tv.last_lobby_hash || now_ms >= tv.last_lobby_state_ms + TV_LOBBY_STATE_MS) {
        tv.last_lobby_hash = h;
        tv.last_lobby_state_ms = now_ms;
        tv.backend->tv_lobby_state(tv.backend->self, &st);
    }
}

void recomp_live_tv_format_overlay(RecompOverlayText *text)
{
    recomp_overlay_clear(text);
    const bool show_notice = tv.notice[0] != '\0' && tv.now_ms < tv.notice_until_ms;

    if (tv.mode == RECOMP_LIVE_TV_BROWSER) {
        recomp_overlay_set_title(text, "DOA TV — Live Public Lobbies");
        if (show_notice) recomp_overlay_add_line(text, "%s", tv.notice);
        if (tv.row_count == 0u) {
            recomp_overlay_add_line(text, tv.list_req != 0u ? "Searching for live lobbies..."
                                                            : "No public lobbies online right now.");
        } else {
            const int max_lines = show_notice ? 6 : 7;
            int start = tv.selected_row >= max_lines ? tv.selected_row - max_lines + 1 : 0;
            for (int i = start; i < (int)tv.row_count && i < start + max_lines; ++i) {
                const RecompLiveTvRow *r = &tv.rows[i];
                const uint32_t cur = r->session.slots[0] + r->session.slots[2];
                const uint32_t cap = cur + r->session.slots[1] + r->session.slots[3];
                const char *sel = i == tv.selected_row ? ">" : " ";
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

    if (tv.mode == RECOMP_LIVE_TV_WATCHING) {
        if (tv.overlay_hidden && tv.offer_seconds == 0u && !show_notice) return;
        const bool fight = tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
        const char *host_name = tv.has_watch_session ? tv.watch_session.host.gamertag : "Lobby";
        char title[RECOMP_OVERLAY_LINE_SIZE];
        snprintf(title, sizeof title, "DOA TV  [%s]  %s  (%u/%u viewers)",
            fight ? "LIVE FIGHT" : "BETWEEN MATCHES", host_name,
            (unsigned)tv.watch_viewers, (unsigned)(tv.watch_max != 0u ? tv.watch_max : 16u));
        recomp_overlay_set_title(text, title);
        if (tv.offer_seconds != 0u) {
            recomp_overlay_add_line(text, "SLOT OPEN! Press A to Join now, or B to decline (%us)",
                (unsigned)tv.offer_seconds);
        } else if (tv.waitlist_pos != 0u) {
            recomp_overlay_add_line(text, "Waitlist #%u — waiting for an open slot", (unsigned)tv.waitlist_pos);
        }
        if (show_notice) recomp_overlay_add_line(text, "%s", tv.notice);
        if (tv.offer_seconds != 0u) {
            recomp_overlay_set_hint(text, "A Join Now   B Decline Slot");
        } else {
            const bool open = watched_lobby_open_now();
            recomp_overlay_set_hint(text,
                !open ? (tv.waitlist_pos != 0u
                         ? "A Leave Waitlist   LB/RB Switch   Back Hide UI   B Leave TV"
                         : "A Join Waitlist   LB/RB Switch   Back Hide UI   B Leave TV")
                      : "A Join Lobby   LB/RB Switch   Back Hide UI   B Leave TV");
        }
        return;
    }

    if (!recomp_live_tv_guest_ready() || tv.backend == NULL) {
        if (show_notice) recomp_overlay_set_hint(text, tv.notice);
        return;
    }
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    if (screen.live_page == TV_PAGE_MAIN_MENU) {
        if (show_notice) recomp_overlay_set_hint(text, tv.notice);
        else if (!tv.native_ui) recomp_overlay_set_hint(text, "RB / W: DOA TV (Spectate Live Lobbies)");
    } else if (screen.live_page == TV_PAGE_SEARCH_RESULTS && tv.search_substate == 3 && tv.search_count > 0) {
        recomp_overlay_set_hint(text, show_notice ? tv.notice : "RB / W: Spectate highlighted lobby (keeps slot empty)");
    } else if (screen.live_page == TV_PAGE_FRIEND_LIST) {
        RecompLiveFriend f;
        if (highlighted_spectating_friend(&f)) {
            char hint[RECOMP_OVERLAY_HINT_SIZE];
            snprintf(hint, sizeof hint, "%s is Spectating — RB / W: Watch same lobby", f.gamertag);
            recomp_overlay_set_hint(text, hint);
        }
    } else if (!kid_zero(tv.real_kid)) {
        const bool is_host = recomp_game_live_is_host();
        const bool in_fight = screen.match_role == TV_MATCH_ROLE_FIGHT || recomp_game_round_live();
        char hint[RECOMP_OVERLAY_HINT_SIZE];
        hint[0] = '\0';
        if (show_notice) {
            snprintf(hint, sizeof hint, "%s", tv.notice);
        } else if (!is_host && in_fight && (tv.lobby_viewers > 0u || tv.step_back_after_match)) {
            snprintf(hint, sizeof hint, "Viewers: %u   %s", (unsigned)tv.lobby_viewers,
                tv.step_back_after_match ? "Spectate after match: ON (RB to cancel)"
                                         : "RB / W: Spectate after this match");
        } else if (!is_host && screen.live_page == TV_PAGE_SESSION_LOBBY) {
            snprintf(hint, sizeof hint, "Viewers: %u   RB / W: Step back to Spectate",
                (unsigned)tv.lobby_viewers);
        } else if (tv.lobby_viewers > 0u) {
            snprintf(hint, sizeof hint, "DOA TV Viewers: %u", (unsigned)tv.lobby_viewers);
        }
        if (hint[0] != '\0') recomp_overlay_set_hint(text, hint);
    }
}

void recomp_live_tv_tick(uint64_t now_ms)
{
    sync_backend();
    tv.now_ms = now_ms;
    poll_requests();

    if (tv.offer_seconds != 0u && tv.offer_deadline_ms != 0u) {
        if (now_ms >= tv.offer_deadline_ms) tv.offer_seconds = 0u;
        else tv.offer_seconds = (uint8_t)((tv.offer_deadline_ms - now_ms + 999u) / 1000u);
    }

    if (tv.mode == RECOMP_LIVE_TV_BROWSER && tv.list_req == 0u && now_ms >= tv.list_ms + TV_LIST_REFRESH_MS)
        start_list_request();

    RecompGameLiveScreen screen;
    memset(&screen, 0, sizeof screen);
    const bool guest_ready = recomp_live_tv_guest_ready();
    if (guest_ready) recomp_game_live_screen(&screen);
    const bool session_empty = guest_ready && *recomp_memory_u32(TV_SESSION_PLAYER_COUNT) == 0u;
    const bool on_lobby_page = guest_ready && screen.live_page == TV_PAGE_SESSION_LOBBY;
    const bool on_nav_page = guest_ready &&
        (screen.live_page == TV_PAGE_MAIN_MENU || screen.live_page == TV_PAGE_SEARCH_RESULTS ||
         screen.live_page == TV_PAGE_FRIEND_LIST);

    if (tv.shadow_closing_ina != 0u && (!guest_ready || (session_empty && !on_lobby_page)))
        tv.shadow_closing_ina = 0u;

    /* Wait until both the session roster is cleared AND session_lobby has exited
       case 4 so online_session_join never overwrites g_online_state == 6. */
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && tv.shadow_join_pending && tv.watch_req == 0u &&
        tv.has_watch_session && session_empty && !on_lobby_page) {
        tv.shadow_join_pending = false;
        recomp_live_tv_trigger_session_join(&tv.watch_session, true);
    }

    if (tv.mode == RECOMP_LIVE_TV_WATCHING && tv.shadow_joined && on_nav_page &&
        *recomp_memory_u32(TV_ONLINE_STATE) == 0xau) {
        recomp_live_tv_enter_lobby_page();
    }

    if (tv.mode == RECOMP_LIVE_TV_JOINING && tv.join_ready && session_empty && !on_lobby_page) {
        tv.mode = RECOMP_LIVE_TV_IDLE;
        tv.join_ready = false;
        tv.real_join_enter_lobby = true;
        recomp_live_tv_trigger_session_join(&tv.join_session, false);
    }

    if (tv.real_join_enter_lobby && guest_ready) {
        if (on_lobby_page) {
            tv.real_join_enter_lobby = false;
        } else if (on_nav_page && !session_empty && *recomp_memory_u32(TV_ONLINE_STATE) == 0xau) {
            recomp_live_tv_enter_lobby_page();
            tv.real_join_enter_lobby = false;
        }
    }

    if (tv.mode == RECOMP_LIVE_TV_STEPPING && session_empty && !on_lobby_page) {
        uint8_t target[8];
        memcpy(target, tv.step_back_kid, 8u);
        memset(tv.step_back_kid, 0, sizeof tv.step_back_kid);
        tv.mode = RECOMP_LIVE_TV_IDLE;
        recomp_live_tv_watch_kid(target);
    }

    if (tv.reopen_browser_on_main_menu && tv.mode == RECOMP_LIVE_TV_IDLE && guest_ready &&
        screen.live_page == TV_PAGE_MAIN_MENU && session_empty &&
        *recomp_memory(TV_LIVE_PAGES + 0x98u, 1u) == 0u) {
        recomp_live_tv_open_browser();
    }

    tick_real_lobby_host(now_ms);

    RecompOverlayText overlay;
    if (tv.native_ui && (tv.mode == RECOMP_LIVE_TV_BROWSER || tv.mode == RECOMP_LIVE_TV_WATCHING)) {
        /* Rendered natively inside DOA2U's 2D layer by live_tv_ui.c. */
        recomp_overlay_clear(&overlay);
    } else {
        recomp_live_tv_format_overlay(&overlay);
    }
    recomp_overlay_publish(RECOMP_OVERLAY_SPECTATOR, &overlay);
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
    sync_backend();
    if (gamepad == NULL || tv.backend == NULL) return false;
    const uint32_t active_port = recomp_live_tv_guest_ready() ? recomp_game_active_pad() : 0u;
    if (port != active_port) return false;
    tv.now_ms = now_ms;

    const uint32_t cur = pad_mask(gamepad);
    const uint32_t pressed = cur & ~tv.prev_buttons;
    tv.prev_buttons = cur;
    tv.swallow_buttons &= cur;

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

    if (tv.mode == RECOMP_LIVE_TV_BROWSER) {
        if (tv.row_count > 0u) {
            const int n = (int)tv.row_count;
            if (btn_left) {
                tv.selected_row = tv.selected_row > 0 ? tv.selected_row - 1 : n - 1;
                play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_right) {
                tv.selected_row = (tv.selected_row + 1) % n;
                play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_up) {
                if (n > 2) tv.selected_row = tv.selected_row >= 2 ? tv.selected_row - 2 : (n - 1);
                else tv.selected_row = tv.selected_row > 0 ? tv.selected_row - 1 : n - 1;
                play_ui_sfx(TV_SFX_MOVE);
            } else if (btn_down) {
                if (n > 2) tv.selected_row = tv.selected_row + 2 < n ? tv.selected_row + 2 : (tv.selected_row & 1);
                else tv.selected_row = (tv.selected_row + 1) % n;
                play_ui_sfx(TV_SFX_MOVE);
            }
        }
        if (btn_a && tv.row_count > 0u && tv.selected_row >= 0 && (uint32_t)tv.selected_row < tv.row_count) {
            play_ui_sfx(TV_SFX_CONFIRM);
            recomp_live_tv_watch_kid(tv.rows[tv.selected_row].session.id.kid);
        } else if (btn_x) {
            play_ui_sfx(TV_SFX_MOVE);
            start_list_request();
        } else if (btn_b) {
            play_ui_sfx(TV_SFX_CANCEL);
            recomp_live_tv_close_browser();
        }
        tv.swallow_buttons |= cur;
        clear_gamepad(gamepad);
        return true;
    }

    if (tv.mode == RECOMP_LIVE_TV_WATCHING) {
        if (tv.offer_seconds != 0u) {
            if (btn_a) {
                play_ui_sfx(TV_SFX_CONFIRM);
                recomp_live_tv_request_join();
            } else if (btn_b) {
                play_ui_sfx(TV_SFX_CANCEL);
                send_tv_watch(tv.watch_kid, RECOMP_LIVE_TV_ACTION_WAITLIST_LEAVE);
                clear_waitlist_offer();
                tv_set_notice("Declined slot offer");
            }
            tv.swallow_buttons |= cur;
            clear_gamepad(gamepad);
            return true;
        }
        bool handled = true;
        if (btn_back) {
            recomp_live_tv_toggle_overlay();
        } else if (btn_lb) {
            play_ui_sfx(TV_SFX_MOVE);
            recomp_live_tv_channel_step(-1);
        } else if (btn_rb) {
            play_ui_sfx(TV_SFX_MOVE);
            recomp_live_tv_channel_step(1);
        } else if (btn_a) {
            play_ui_sfx(TV_SFX_CONFIRM);
            recomp_live_tv_request_join();
        } else if (btn_b) {
            const bool on_lobby = guest_on_lobby_page();
            play_ui_sfx(TV_SFX_CANCEL);
            recomp_live_tv_leave();
            if (tv.native_ui) {
                if (on_lobby) tv.reopen_browser_on_main_menu = true;
                else recomp_live_tv_open_browser();
            }
        } else {
            handled = false;
        }
        if (handled) {
            tv.swallow_buttons |= cur;
            clear_gamepad(gamepad);
            return true;
        }
        if (tv.swallow_buttons != 0u) {
            strip_swallowed_buttons(gamepad, tv.swallow_buttons);
            return true;
        }
        return false;
    }

    if (tv.mode == RECOMP_LIVE_TV_JOINING || tv.mode == RECOMP_LIVE_TV_STEPPING) {
        tv.swallow_buttons |= cur;
        clear_gamepad(gamepad);
        return true;
    }

    if (tv.swallow_buttons != 0u) {
        strip_swallowed_buttons(gamepad, tv.swallow_buttons);
        if (tv.mode == RECOMP_LIVE_TV_IDLE) return false;
    }

    if (tv.mode == RECOMP_LIVE_TV_IDLE && btn_rb && recomp_live_tv_guest_ready()) {
        RecompGameLiveScreen screen;
        recomp_game_live_screen(&screen);
        bool handled = false;
        if (screen.live_page == TV_PAGE_MAIN_MENU) {
            recomp_live_tv_open_browser();
            handled = true;
        } else if (screen.live_page == TV_PAGE_SEARCH_RESULTS && tv.search_substate == 3 &&
            tv.search_cursor >= 0 && tv.search_cursor < tv.search_count) {
            const uint32_t rec_addr = TV_SEARCH_RECORDS + (uint32_t)tv.search_cursor * TV_SEARCH_RECORD_BYTES;
            uint8_t kid[8];
            memcpy(kid, recomp_memory(rec_addr + 0x04u, 8u), 8u);
            if (!kid_zero(kid)) {
                recomp_live_tv_watch_kid(kid);
                handled = true;
            }
        } else if (screen.live_page == TV_PAGE_FRIEND_LIST) {
            RecompLiveFriend f;
            if (highlighted_spectating_friend(&f)) {
                recomp_live_tv_watch_kid(f.session_kid);
                handled = true;
            }
        } else if (!kid_zero(tv.real_kid) && !recomp_game_live_is_host()) {
            handled = recomp_live_tv_request_step_back();
        }
        if (handled) clear_gamepad(gamepad);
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
        tv.search_substate = (int)*recomp_memory_u32(ctx + 0x124u);
        tv.search_cursor = (int)*recomp_memory_u32(ctx + 0x128u);
        tv.search_count = (int)*recomp_memory_u32(ctx + 0x12cu);
    }
}

static void tv_friend_list_update(void)
{
    const uint32_t ctx = kernel_arg(1u);
    sub_002AFC30();
    if (ctx != 0u && recomp_live_tv_guest_ready()) {
        tv.friend_cursor = (int)*recomp_memory_u32(ctx + 0x264u);
        tv.friend_count = (int)*recomp_memory_u32(ctx + 0x268u);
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
