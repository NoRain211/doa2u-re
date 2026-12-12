/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv.h"
#include "live_tv_internal.h"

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
    TV_END_STEP_MS = 5000u, /* a step of a watched fight's end goes on without the game after this */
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
    RecompLiveRequest watch_find_req;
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
    uint8_t end_step;            /* TV_END_*: where the game is in leaving a watched fight */
    bool end_leave;              /* the game's shadow session goes once it has left the fight */
    uint64_t end_ms;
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

    /* Transient status toast shown in the overlay. */
    char notice[96];
    uint64_t notice_until_ms;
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

static uint64_t shadow_slot0_xuid(void)
{
    RecompLiveUser me;
    local_user_or_zero(&me);
    return recomp_live_tv_shadow_slot0_xuid(tv.has_watch_state ? &tv.watch_state : NULL, &me);
}

static bool guest_on_lobby_page(void)
{
    if (!recomp_live_tv_guest_ready()) return false;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    return screen.live_page == TV_PAGE_SESSION_LOBBY;
}

enum { TV_END_NONE, TV_END_ABORT, TV_END_LOBBY };

static void end_shadow_fight(bool then_leave);

static void close_shadow_session(void)
{
    if (!tv.shadow_joined && !guest_on_lobby_page()) return;
    tv.shadow_closing_ina = recomp_live_tv_shadow_host_ina();
    if (tv.shadow_joined) {
        tv.shadow_joined = false;
        /* Taking the session away under a watched fight strands the game on it. */
        if (recomp_live_tv_guest_ready() && recomp_game_in_fight()) {
            end_shadow_fight(true);
            return;
        }
    }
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

bool recomp_live_tv_highlighted_friend(int cursor, RecompLiveFriend *out)
{
    if (tv.backend == NULL || tv.backend->friends == NULL || cursor < 0) return false;
    RecompLiveFriend friends[RECOMP_LIVE_MAX_FRIENDS];
    const uint32_t fcount = tv.backend->friends(tv.backend->self, friends, RECOMP_LIVE_MAX_FRIENDS);
    if ((uint32_t)cursor >= fcount) return false;
    const RecompLiveFriend *f = &friends[cursor];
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
        recomp_live_transport_inject_guest(recomp_live_tv_shadow_host_ina(), buf, n);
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
    if (ns != 0u) recomp_live_transport_inject_guest(recomp_live_tv_shadow_host_ina(), settings_pkt, ns);

    uint8_t roster_pkt[8u + RECOMP_LIVE_TV_MAX_PLAYERS * TV_SESSION_PLAYER_BYTES];
    const size_t nr = recomp_live_tv_build_type10(roster_pkt, sizeof roster_pkt, &tv.watch_state, &me);
    if (nr != 0u) recomp_live_transport_inject_guest(recomp_live_tv_shadow_host_ina(), roster_pkt, nr);
}

static void shadow_inject_role(uint32_t match_role, uint8_t subtype)
{
    uint8_t buf[20];
    const size_t n = recomp_live_tv_build_msg08_role(buf, sizeof buf, subtype,
        shadow_slot0_xuid(), match_role, ++tv.shadow_msg08_seq);
    if (n != 0u) recomp_live_transport_inject_guest(recomp_live_tv_shadow_host_ina(), buf, n);
}

static bool valid_relayed_msg10(uint8_t stream_kind, const uint8_t *record, uint16_t size)
{
    if (record == NULL || size < 0x18u || size > RECOMP_LIVE_TV_MAX_PAYLOAD) return false;
    const uint32_t subtype = get32(record + 0x10u) & 0x7fffffffu;
    const uint32_t embedded = get32(record + 0x14u);
    if (embedded != (uint32_t)size) return false;
    switch (stream_kind) {
    case RECOMP_LIVE_TV_STREAM_HEADER:
        return (subtype == 2u && size == 0x1du) || (subtype == 3u && size == 0x21u);
    case RECOMP_LIVE_TV_STREAM_FRAME:
        return (subtype == 4u && size == 0x170u) || (subtype == 5u && size == 0x19du);
    case RECOMP_LIVE_TV_STREAM_END:
        return subtype == 10u && size == 0x19u;
    default:
        return false;
    }
}

static void shadow_inject_msg10(const uint8_t *record, uint16_t size, bool first)
{
    if (record == NULL || size < 0x18u) return;
    uint8_t buf[3u + RECOMP_LIVE_TV_MAX_PAYLOAD];
    const size_t n = recomp_live_tv_wrap_msg10(buf, sizeof buf, record, size, shadow_slot0_xuid(), first);
    if (n != 0u && recomp_live_game_datagram_ok(buf, n))
        recomp_live_transport_inject_guest(recomp_live_tv_shadow_host_ina(), buf, n);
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
            shadow_inject_role(TV_MATCH_ROLE_ACTIVE, 2u);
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
                ? TV_MATCH_ROLE_ACTIVE : TV_MATCH_ROLE_LOBBY;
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

/* Nothing a host sends ends a watched fight for sure: the game takes a msg10 END
   only in match role 5 with the stream running (0x2998b8), and role 5 counts down
   into the next match. Its battle task (0xdb030) ends the fight on the abort flag
   instead, at a match's end and mid-round alike, and role 1 puts the lobby page
   behind it. A viewer who is leaving loses its session once that page is back.
   Both are sent here, while the shadow host's identity is still this lobby's. */
static void end_shadow_fight(bool then_leave)
{
    tv.end_leave = tv.end_leave || then_leave;
    if (tv.end_step != TV_END_NONE) return;
    shadow_inject_role(TV_MATCH_ROLE_LOBBY, 4u);
    *recomp_memory_u32(TV_BATTLE_ABORT) = 1u;
    tv.end_step = TV_END_ABORT;
    tv.end_ms = tv.now_ms + TV_END_STEP_MS;
}

/* The watched lobby stopped fighting. */
static void shadow_back_to_lobby(void)
{
    if (recomp_live_tv_guest_ready() && recomp_game_in_fight()) end_shadow_fight(false);
    else if (tv.end_step == TV_END_NONE) shadow_inject_role(TV_MATCH_ROLE_LOBBY, 4u);
}

static void drop_shadow_end(bool guest_ready)
{
    /* The flag never stays for a later fight. */
    if (tv.end_step == TV_END_ABORT && guest_ready) *recomp_memory_u32(TV_BATTLE_ABORT) = 0u;
    tv.end_step = TV_END_NONE;
    tv.end_leave = false;
}

static void tick_shadow_end(uint64_t now_ms, bool guest_ready, bool session_empty, bool on_lobby_page)
{
    if (session_empty) drop_shadow_end(guest_ready); /* nothing left to end or leave */
    if (tv.end_step == TV_END_NONE) return;
    const bool late = !guest_ready || now_ms >= tv.end_ms;
    if (tv.end_step == TV_END_ABORT) {
        if (!late) {
            /* A game still waiting for the fight's header (2) or first frame (4)
               goes on to its battle task only when that state changes (0xd0cf0). */
            uint32_t *state = recomp_memory_u32(TV_MSG10_STATE);
            if (*state == 2u || *state == 4u) *state = 0u;
            if (*recomp_memory_u32(TV_BATTLE_ABORT) != 0u || recomp_game_in_fight()) return;
        }
        const bool leave = tv.end_leave;
        drop_shadow_end(guest_ready);
        if (leave) {
            tv.end_leave = true;
            tv.end_step = TV_END_LOBBY;
            tv.end_ms = now_ms + TV_END_STEP_MS;
        } else if (tv.has_watch_state && (tv.watch_state.flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u) {
            shadow_inject_role(TV_MATCH_ROLE_ACTIVE, 4u); /* the lobby went into its next match meanwhile */
        }
        return;
    }
    if (!late && !on_lobby_page) return;
    drop_shadow_end(guest_ready);
    recomp_live_tv_leave_guest_session();
}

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
            "%.*s", (int)sizeof state->players[0].gamertag, state->players[0].gamertag);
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
        if (was_fighting && !now_fighting) shadow_back_to_lobby();
        else if (now_fighting && !was_fighting && tv.end_step == TV_END_NONE)
            shadow_inject_role(TV_MATCH_ROLE_ACTIVE, 4u);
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
    if (!valid_relayed_msg10(frame->stream_kind, frame->data, frame->size)) return;

    if (frame->stream_kind == RECOMP_LIVE_TV_STREAM_HEADER) {
        memcpy(tv.cached_header, frame->data, frame->size);
        tv.cached_header_size = frame->size;
        if (tv.shadow_joined) shadow_inject_msg10(tv.cached_header, tv.cached_header_size, false);
        return;
    }
    if (frame->stream_kind == RECOMP_LIVE_TV_STREAM_END) {
        /* Older fighters also send an END as a fight starts, before its header. */
        if (tv.cached_header_size == 0u) return;
        tv.cached_header_size = 0u;
        tv.watch_state.flags &= (uint8_t)~RECOMP_LIVE_TV_FLAG_IN_FIGHT;
        if (tv.shadow_joined) shadow_back_to_lobby();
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

static bool active_real_fighter(void);

static void return_to_browser_after_watch(bool on_lobby)
{
    tv.mode = RECOMP_LIVE_TV_IDLE;
    if (!on_lobby) {
        recomp_live_tv_open_browser();
        if (tv.mode == RECOMP_LIVE_TV_BROWSER) return;
    }
    if (!active_real_fighter()) tv.reopen_browser_on_main_menu = true;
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
            release_req(&tv.watch_find_req);
            tv.shadow_join_pending = false;
            clear_waitlist_offer();
            tv.join_after_match = false;
            tv_set_notice("Host closed lobby");
            return_to_browser_after_watch(on_lobby);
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
    release_req(&tv.list_req);
    release_req(&tv.watch_req);
    release_req(&tv.watch_find_req);
    release_req(&tv.join_find_req);
    const RecompLiveBackend *backend = tv.backend;
    const bool native_ui = tv.native_ui;
    drop_shadow_end(recomp_live_tv_guest_ready());
    memset(&tv, 0, sizeof tv);
    tv.backend = backend;
    tv.native_ui = native_ui;
    recomp_live_tv_input_reset();
    recomp_live_transport_set_guest_send_interceptor(backend != NULL ? tv_guest_send_interceptor : NULL);
    RecompOverlayText empty;
    recomp_overlay_clear(&empty);
    recomp_overlay_publish(RECOMP_OVERLAY_SPECTATOR, &empty);
}

void recomp_live_tv_on_logoff(void)
{
    if (tv.mode == RECOMP_LIVE_TV_WATCHING || tv.shadow_joined) close_shadow_session();
    recomp_live_tv_reset();
}

void recomp_live_tv_set_native_ui(bool enabled)
{
    tv.native_ui = enabled;
}

static bool active_real_fighter(void)
{
    if (recomp_live_rollback_active()) return true;
    if (!recomp_live_tv_guest_ready()) return false;
    if (recomp_game_in_active_fight()) return true;
    return recomp_game_in_fight() && recomp_game_live_fight_pair(NULL, NULL);
}

/* Single source of truth for whether DOA2U is sitting idle on a DOA ONLINE
   frontend menu (positive allowlist: g_game_mode == 21 or the Live scene, no
   fight/rollback, no Live overlay page, and match_role <= lobby). A lobby's
   first fight, played or watched, sets g_game_mode to its battle mode
   (0x2a8ab0) and nothing sets 21 again, so the scene tells the frontend then. */
static bool live_tv_frontend_idle_screen(const RecompGameLiveScreen *screen)
{
    return (screen->game_mode == TV_GAME_MODE_LIVE || screen->scene == TV_SCENE_LIVE) &&
        screen->live_overlay < 0 &&
        screen->match_role <= TV_MATCH_ROLE_LOBBY &&
        !recomp_game_in_fight() &&
        !recomp_game_round_live() &&
        !recomp_live_rollback_active();
}

/* Root state-machine invariant: an active fighter in a real match can never
   be in a DOA TV mode, hold pending transitions, or intercept pad inputs.
   Cancels any stale DOA TV state without touching the real guest session. */
bool recomp_live_tv_enforce_fighter_isolation(void)
{
    if (!active_real_fighter()) return false;
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && !kid_zero(tv.watch_kid))
        send_tv_watch(tv.watch_kid, RECOMP_LIVE_TV_ACTION_LEAVE);
    const bool had_active = tv.mode != RECOMP_LIVE_TV_IDLE || tv.shadow_joined ||
        tv.shadow_join_pending || tv.reopen_browser_on_main_menu ||
        tv.real_join_enter_lobby || tv.join_after_match || tv.step_back_after_match ||
        tv.notice_until_ms != 0u || tv.offer_seconds != 0u || tv.waitlist_pos != 0u;
    if (had_active) {
        release_req(&tv.list_req);
        release_req(&tv.watch_find_req);
        release_req(&tv.join_find_req);
        tv.mode = RECOMP_LIVE_TV_IDLE;
        tv.shadow_joined = false;
        tv.shadow_join_pending = false;
        tv.shadow_want_first_frame = false;
        tv.reopen_browser_on_main_menu = false;
        tv.real_join_enter_lobby = false;
        tv.join_after_match = false;
        tv.join_ready = false;
        tv.step_back_after_match = false;
        memset(tv.step_back_kid, 0, sizeof tv.step_back_kid);
        clear_waitlist_offer();
        tv_set_notice(NULL);
        recomp_live_tv_input_reset();
    }
    return true;
}

void recomp_live_tv_ui_snapshot(RecompLiveTvUiSnapshot *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    if (recomp_live_tv_enforce_fighter_isolation()) {
        out->mode = RECOMP_LIVE_TV_IDLE;
        return;
    }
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
        snprintf(out->host_name, sizeof out->host_name, "%.*s",
            (int)sizeof tv.watch_session.host.gamertag, tv.watch_session.host.gamertag);
    else if (tv.has_watch_state && tv.watch_state.player_count > 0u)
        snprintf(out->host_name, sizeof out->host_name, "%.*s",
            (int)sizeof tv.watch_state.players[0].gamertag, tv.watch_state.players[0].gamertag);
    if (tv.has_watch_state) {
        for (uint8_t i = 0u; i < tv.watch_state.player_count && i < RECOMP_LIVE_TV_MAX_PLAYERS; ++i) {
            if (tv.watch_state.fighter0_xuid != 0u && tv.watch_state.players[i].xuid == tv.watch_state.fighter0_xuid)
                snprintf(out->fighter0, sizeof out->fighter0, "%.*s",
                    (int)sizeof tv.watch_state.players[i].gamertag, tv.watch_state.players[i].gamertag);
            else if (tv.watch_state.fighter1_xuid != 0u && tv.watch_state.players[i].xuid == tv.watch_state.fighter1_xuid)
                snprintf(out->fighter1, sizeof out->fighter1, "%.*s",
                    (int)sizeof tv.watch_state.players[i].gamertag, tv.watch_state.players[i].gamertag);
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
    if (recomp_live_tv_enforce_fighter_isolation()) return;
    if (recomp_live_tv_guest_ready()) {
        RecompGameLiveScreen screen;
        recomp_game_live_screen(&screen);
        if (!live_tv_frontend_idle_screen(&screen)) return;
    }
    tv.reopen_browser_on_main_menu = false;
    tv.mode = RECOMP_LIVE_TV_BROWSER;
    tv.overlay_hidden = false;
    recomp_live_tv_input_swallow_held();
    start_list_request();
}

void recomp_live_tv_close_browser(void)
{
    if (tv.mode == RECOMP_LIVE_TV_BROWSER) tv.mode = RECOMP_LIVE_TV_IDLE;
}

bool recomp_live_tv_watch_kid(const uint8_t kid[8])
{
    sync_backend();
    if (recomp_live_tv_enforce_fighter_isolation()) return false;
    if (kid == NULL || kid_zero(kid) || tv.backend == NULL || tv.backend->tv_watch == NULL) return false;
    if (!send_tv_watch(kid, RECOMP_LIVE_TV_ACTION_WATCH)) {
        tv_set_notice("Could not spectate lobby");
        return false;
    }
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && memcmp(tv.watch_kid, kid, 8u) != 0) close_shadow_session();
    release_req(&tv.watch_find_req);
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
        if (tv.backend->find != NULL) tv.watch_find_req = tv.backend->find(tv.backend->self, kid);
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
    return true;
}

void recomp_live_tv_leave(void)
{
    if (tv.mode == RECOMP_LIVE_TV_IDLE) return;
    if (tv.mode == RECOMP_LIVE_TV_BROWSER) {
        tv.mode = RECOMP_LIVE_TV_IDLE;
        return;
    }
    close_shadow_session();
    release_req(&tv.watch_find_req);
    send_tv_watch(tv.watch_kid, RECOMP_LIVE_TV_ACTION_LEAVE);
    tv.mode = RECOMP_LIVE_TV_IDLE;
    tv.shadow_join_pending = false;
    tv.join_after_match = false;
    clear_waitlist_offer();
}

static bool begin_real_join(uint8_t watch_action)
{
    if (tv.backend == NULL || tv.backend->find == NULL) {
        tv_set_notice("Could not join lobby");
        return false;
    }
    const RecompLiveRequest find_req = tv.backend->find(tv.backend->self, tv.watch_kid);
    if (find_req == 0u) {
        tv_set_notice("Could not join lobby");
        return false;
    }
    close_shadow_session();
    release_req(&tv.watch_find_req);
    release_req(&tv.join_find_req);
    tv.join_find_req = find_req;
    send_tv_watch(tv.watch_kid, watch_action);
    tv.mode = RECOMP_LIVE_TV_JOINING;
    tv.join_after_match = false;
    tv.reopen_browser_on_main_menu = false;
    clear_waitlist_offer();
    tv.join_ready = false;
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

bool recomp_live_tv_menu_shortcuts_allowed(void)
{
    if (!recomp_live_tv_guest_ready() || recomp_live_tv_real_kid_active()) return false;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    return live_tv_frontend_idle_screen(&screen) && screen.session_players == 0u;
}

bool recomp_live_tv_can_step_back_now(void)
{
    if (!recomp_live_tv_guest_ready() || !recomp_live_tv_real_kid_active() || recomp_game_live_is_host())
        return false;
    RecompGameLiveScreen screen;
    recomp_game_live_screen(&screen);
    return live_tv_frontend_idle_screen(&screen) && screen.live_page == TV_PAGE_SESSION_LOBBY;
}

bool recomp_live_tv_request_step_back(void)
{
    if (tv.mode != RECOMP_LIVE_TV_IDLE || !recomp_live_tv_guest_ready()) return false;
    if (kid_zero(tv.real_kid) || recomp_game_live_is_host()) return false;
    if (!recomp_live_tv_can_step_back_now()) {
        tv.step_back_after_match = !tv.step_back_after_match;
        tv_set_notice(tv.step_back_after_match ? "Will step back to spectate after match"
                                               : "Cancelled spectate after match");
        return true;
    }
    memcpy(tv.step_back_kid, tv.real_kid, 8u);
    tv.step_back_after_match = false;
    tv.mode = RECOMP_LIVE_TV_STEPPING;
    recomp_live_tv_leave_guest_session();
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
                    tv.offer_deadline_ms = status.offer_seconds != 0u
                        ? tv.now_ms + (uint64_t)status.offer_seconds * 1000u : 0u;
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

    if (tv.watch_find_req != 0u) {
        const RecompLiveStatus st = tv.backend->poll(tv.backend->self, tv.watch_find_req, &hr);
        if (st != RECOMP_LIVE_PENDING) {
            if (st == RECOMP_LIVE_DONE && tv.backend->results != NULL) {
                RecompLiveSession found;
                if (tv.backend->results(tv.backend->self, tv.watch_find_req, &found, 1u) == 1u &&
                    memcmp(found.id.kid, tv.watch_kid, 8u) == 0) {
                    tv.watch_session = found;
                    tv.has_watch_session = true;
                }
            }
            release_req(&tv.watch_find_req);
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

    if (tv.step_back_after_match && !recomp_game_live_is_host() && recomp_live_tv_can_step_back_now()) {
        recomp_live_tv_request_step_back();
        return;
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

void recomp_live_tv_tick(uint64_t now_ms)
{
    if (recomp_live_rollback_active() && recomp_live_rollback_hidden()) return;
    sync_backend();
    tv.now_ms = now_ms;
    poll_requests();
    (void)recomp_live_tv_enforce_fighter_isolation();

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
    tick_shadow_end(now_ms, guest_ready, session_empty, on_lobby_page);
    /* A viewer comes back to a lobby page that never opened: the grade it last showed is stale,
       and the game would announce the difference as a grade the viewer just won or lost. */
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && guest_ready && !on_lobby_page)
        *recomp_memory_u32(TV_LOBBY_GRADE_SEEN) = *recomp_memory_u32(TV_GRADE);
    const bool on_nav_page = guest_ready &&
        (screen.live_page == TV_PAGE_MAIN_MENU || screen.live_page == TV_PAGE_SEARCH_RESULTS ||
         screen.live_page == TV_PAGE_FRIEND_LIST);

    if (tv.shadow_closing_ina != 0u && (!guest_ready || (session_empty && !on_lobby_page)))
        tv.shadow_closing_ina = 0u;

    /* Wait until both the session roster is cleared AND session_lobby has exited
       case 4 so online_session_join never overwrites g_online_state == 6. */
    if (tv.mode == RECOMP_LIVE_TV_WATCHING && tv.shadow_join_pending && tv.watch_req == 0u &&
        tv.watch_find_req == 0u && tv.has_watch_session && session_empty && !on_lobby_page) {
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
        live_tv_frontend_idle_screen(&screen) && screen.live_page == TV_PAGE_MAIN_MENU && session_empty &&
        *recomp_memory(TV_LIVE_PAGES + 0x98u, 1u) == 0u) {
        recomp_live_tv_open_browser();
    }

    tick_real_lobby_host(now_ms);

    RecompOverlayText overlay;
    if (tv.native_ui && (tv.mode == RECOMP_LIVE_TV_BROWSER || tv.mode == RECOMP_LIVE_TV_WATCHING)) {
        /* Rendered natively inside DOA2U's 2D layer when native UI is enabled. */
        recomp_overlay_clear(&overlay);
    } else {
        recomp_live_tv_format_overlay(&overlay);
    }
    recomp_overlay_publish(RECOMP_OVERLAY_SPECTATOR, &overlay);
}

/* ---- Narrow bridge for live_tv_input.c --------------------------------- */

void recomp_live_tv_sync_backend(void) { sync_backend(); }
bool recomp_live_tv_has_backend(void) { return tv.backend != NULL; }
void recomp_live_tv_set_now_ms(uint64_t now_ms) { tv.now_ms = now_ms; }
bool recomp_live_tv_native_ui_enabled(void) { return tv.native_ui; }
bool recomp_live_tv_real_kid_active(void) { return !kid_zero(tv.real_kid); }
bool recomp_live_tv_step_back_queued(void) { return tv.step_back_after_match; }

void recomp_live_tv_play_ui_sfx(uint32_t sfx_id)
{
    if (!tv.native_ui || !recomp_live_tv_guest_ready()) return;
    const uint32_t args[2] = {sfx_id, 0u};
    kernel_call_guest(TV_GAME_SFX_PLAY_EX, args, 2u);
}

void recomp_live_tv_set_selected_row(int row)
{
    tv.selected_row = row;
}

void recomp_live_tv_refresh_list(void)
{
    start_list_request();
}

void recomp_live_tv_decline_offer(void)
{
    send_tv_watch(tv.watch_kid, RECOMP_LIVE_TV_ACTION_WAITLIST_LEAVE);
    clear_waitlist_offer();
    tv_set_notice("Declined slot offer");
}

void recomp_live_tv_leave_from_pad(void)
{
    const bool on_lobby = guest_on_lobby_page();
    recomp_live_tv_leave();
    if (tv.native_ui) return_to_browser_after_watch(on_lobby);
}
