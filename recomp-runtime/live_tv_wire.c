/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv_wire.h"

#include "matchmaker_wire.h"

#include <string.h>

enum {
    TV_WIRE_PORT = 1000u,
    TV_WIRE_PLAYER_BYTES = 8u + 4u + 16u + 1u,
    TV_WIRE_LOBBY_STATE_HEAD = MATCH_ASKED + 4u + 8u + 1u + 8u + 8u + 2u + 1u,
    TV_WIRE_PUBLISH_HEAD = MATCH_ASKED + 8u + 1u + 2u,
    TV_WIRE_ROW_HEAD = 4u + 4u + 1u + 1u,
    TV_WIRE_ROW_FIXED = TV_WIRE_ROW_HEAD + 8u + 16u + 8u + 16u + 4u + 16u + 4u + 16u + 16u + 2u,
    TV_WIRE_STATUS_BYTES = 4u + 4u + 8u + 5u,
    TV_WIRE_STATE_HEAD = 8u + 5u + 8u + 8u + 2u + 1u,
    TV_WIRE_FRAME_HEAD = 8u + 1u + 1u + 2u,
    TV_WIRE_NOTIFY_BYTES = 8u + 1u + 1u + 1u + 8u,
    TV_WIRE_SCORE_BYTES = 1u + 2u * (1u + 2u + 2u), /* timer, then per side: character, life, max life */
};

static void put_score(uint8_t *at, const RecompLiveTvScore *score)
{
    at[0] = score->timer;
    for (unsigned side = 0u; side < 2u; ++side, at += 5u) {
        at[1] = score->character[side];
        put16be(at + 2u, (uint16_t)score->life[side]);
        put16be(at + 4u, score->max_life[side]);
    }
}

static void get_score(const uint8_t *at, RecompLiveTvScore *score)
{
    score->timer = at[0];
    for (unsigned side = 0u; side < 2u; ++side, at += 5u) {
        score->character[side] = at[1];
        score->life[side] = (int16_t)get16be(at + 2u);
        score->max_life[side] = get16be(at + 4u);
    }
}

static void copy_tag(char out[RECOMP_LIVE_GAMERTAG_BYTES], const uint8_t *field)
{
    match_copy_tag_n(out, RECOMP_LIVE_GAMERTAG_BYTES, field, RECOMP_LIVE_GAMERTAG_BYTES - 1u);
}

size_t recomp_live_tv_encode_lobby_state(uint8_t *packet, size_t capacity, uint32_t request_id,
    const RecompLiveTvState *state)
{
    static const uint8_t zero[RECOMP_NETPLAY_TOKEN_BYTES] = {0u};
    if (packet == NULL || state == NULL) return 0u;
    if (state->settings_size > RECOMP_LIVE_TV_MAX_SETTINGS ||
        state->player_count > RECOMP_LIVE_TV_MAX_PLAYERS) return 0u;
    const uint16_t set_len = state->settings_size;
    const uint8_t count = state->player_count;
    const size_t size = TV_WIRE_LOBBY_STATE_HEAD + (size_t)set_len + (size_t)count * TV_WIRE_PLAYER_BYTES;
    if (size > capacity) return 0u;
    uint8_t *at = match_header(packet, LIVE_TV_LOBBY_STATE, zero, zero);
    put32be(at, request_id);
    memcpy(at + 4u, state->kid, 8u);
    at[12] = state->flags;
    put64be(at + 13u, state->fighter0_xuid);
    put64be(at + 21u, state->fighter1_xuid);
    put16be(at + 29u, set_len);
    at[31] = count;
    uint8_t *cursor = at + 32u;
    if (set_len != 0u) {
        memcpy(cursor, state->settings, set_len);
        cursor += set_len;
    }
    for (uint8_t i = 0u; i < count; ++i, cursor += TV_WIRE_PLAYER_BYTES) {
        put64be(cursor, state->players[i].xuid);
        memcpy(cursor + 8u, &state->players[i].virtual_ina, 4u);
        memset(cursor + 12u, 0, 16u);
        size_t len = 0u;
        while (len < 15u && state->players[i].gamertag[len] != '\0') ++len;
        memcpy(cursor + 12u, state->players[i].gamertag, len);
        cursor[28] = state->players[i].flags;
    }
    return size;
}

size_t recomp_live_tv_encode_publish(uint8_t *packet, size_t capacity, const uint8_t kid[8],
    uint8_t stream_kind, const uint8_t *payload, uint16_t payload_size)
{
    static const uint8_t zero[RECOMP_NETPLAY_TOKEN_BYTES] = {0u};
    if (packet == NULL || kid == NULL || payload_size > RECOMP_LIVE_TV_MAX_PAYLOAD ||
        (payload == NULL && payload_size != 0u)) return 0u;
    const size_t size = TV_WIRE_PUBLISH_HEAD + (size_t)payload_size;
    if (size > capacity) return 0u;
    uint8_t *at = match_header(packet, LIVE_TV_PUBLISH, zero, zero);
    memcpy(at, kid, 8u);
    at[8] = stream_kind;
    put16be(at + 9u, payload_size);
    if (payload_size != 0u) memcpy(at + 11u, payload, payload_size);
    return size;
}

size_t recomp_live_tv_encode_score(uint8_t *packet, size_t capacity, uint32_t request_id,
    const uint8_t kid[8], const RecompLiveTvScore *score)
{
    static const uint8_t zero[RECOMP_NETPLAY_TOKEN_BYTES] = {0u};
    const size_t size = MATCH_ASKED + 4u + 8u + TV_WIRE_SCORE_BYTES;
    if (packet == NULL || kid == NULL || score == NULL || size > capacity) return 0u;
    uint8_t *at = match_header(packet, LIVE_TV_SCORE, zero, zero);
    put32be(at, request_id);
    memcpy(at + 4u, kid, 8u);
    put_score(at + 12u, score);
    return size;
}

bool recomp_live_tv_decode_row(const uint8_t *body, size_t size, uint32_t *request_id,
    uint32_t *hresult, uint8_t *index, uint8_t *total, RecompLiveTvRow *out)
{
    if (body == NULL || size < TV_WIRE_ROW_HEAD) return false;
    const uint32_t req = get32be(body);
    const uint32_t hr = get32be(body + 4u);
    const uint8_t idx = body[8], tot = body[9];
    if (request_id != NULL) *request_id = req;
    if (hresult != NULL) *hresult = hr;
    if (index != NULL) *index = idx;
    if (total != NULL) *total = tot;
    if (hr != 0u || tot == 0u) return true;
    if (size < TV_WIRE_ROW_FIXED || idx >= tot || idx >= RECOMP_LIVE_MAX_RESULTS || out == NULL) return false;
    const uint8_t *row = body + TV_WIRE_ROW_HEAD;
    const uint32_t attr_size = get16be(row + 104u);
    if (attr_size > RECOMP_LIVE_ATTRIBUTES_BYTES || size < TV_WIRE_ROW_FIXED + attr_size) return false;
    memset(out, 0, sizeof *out);
    memcpy(out->session.id.kid, row, 8u);
    memcpy(out->session.id.key, row + 8u, 16u);
    out->session.host.xuid = get64be(row + 24u);
    copy_tag(out->session.host.gamertag, row + 32u);
    memcpy(&out->session.host.address.virtual_ina, row + 48u, 4u);
    out->session.host.address.port = TV_WIRE_PORT;
    for (unsigned i = 0u; i < RECOMP_LIVE_SESSION_SLOTS; ++i)
        out->session.slots[i] = get32be(row + 52u + 4u * i);
    out->flags = row[68];
    out->spectator_count = row[69];
    out->spectator_max = row[70];
    /* row[71] is the waitlist count; nothing reads it. */
    copy_tag(out->fighter0, row + 72u);
    copy_tag(out->fighter1, row + 88u);
    out->session.attributes_size = attr_size;
    if (attr_size != 0u) memcpy(out->session.attributes, row + 106u, attr_size);
    if (size >= TV_WIRE_ROW_FIXED + attr_size + TV_WIRE_SCORE_BYTES) {
        get_score(body + TV_WIRE_ROW_FIXED + attr_size, &out->score);
        out->has_score = true;
    }
    return true;
}

bool recomp_live_tv_decode_status(const uint8_t *body, size_t size, uint32_t *request_id,
    uint32_t *hresult, RecompLiveTvStatus *out)
{
    if (body == NULL || out == NULL || size < 8u) return false;
    const uint32_t req = get32be(body);
    const uint32_t hr = get32be(body + 4u);
    if (size < TV_WIRE_STATUS_BYTES) {
        if (size != 8u || hr == 0u) return false;
        if (request_id != NULL) *request_id = req;
        if (hresult != NULL) *hresult = hr;
        memset(out, 0, sizeof *out);
        return true;
    }
    if (request_id != NULL) *request_id = req;
    if (hresult != NULL) *hresult = hr;
    memset(out, 0, sizeof *out);
    memcpy(out->kid, body + 8u, 8u);
    out->spectator_count = body[16];
    out->spectator_max = body[17];
    out->waitlist_pos = body[18];
    out->offer_seconds = body[19];
    out->flags = body[20];
    return true;
}

bool recomp_live_tv_decode_state(const uint8_t *body, size_t size, RecompLiveTvState *out)
{
    if (body == NULL || out == NULL || size < TV_WIRE_STATE_HEAD) return false;
    const uint16_t set_len = get16be(body + 29u);
    const uint8_t count = body[31];
    if (set_len > RECOMP_LIVE_TV_MAX_SETTINGS || count > RECOMP_LIVE_TV_MAX_PLAYERS) return false;
    if (size < TV_WIRE_STATE_HEAD + (size_t)set_len + (size_t)count * TV_WIRE_PLAYER_BYTES) return false;
    memset(out, 0, sizeof *out);
    memcpy(out->kid, body, 8u);
    out->flags = body[8];
    out->spectator_count = body[9];
    out->waitlist_pos = body[10];
    out->offer_seconds = body[11];
    out->public_open = body[12];
    out->fighter0_xuid = get64be(body + 13u);
    out->fighter1_xuid = get64be(body + 21u);
    out->settings_size = set_len;
    if (set_len != 0u) memcpy(out->settings, body + TV_WIRE_STATE_HEAD, set_len);
    out->player_count = count;
    const uint8_t *at = body + TV_WIRE_STATE_HEAD + set_len;
    for (uint8_t i = 0u; i < count; ++i, at += TV_WIRE_PLAYER_BYTES) {
        out->players[i].xuid = get64be(at);
        memcpy(&out->players[i].virtual_ina, at + 8u, 4u);
        copy_tag(out->players[i].gamertag, at + 12u);
        out->players[i].flags = at[28];
    }
    return true;
}

bool recomp_live_tv_decode_frame(const uint8_t *body, size_t size, RecompLiveTvFrame *out)
{
    if (body == NULL || out == NULL || size < TV_WIRE_FRAME_HEAD) return false;
    const uint16_t len = get16be(body + 10u);
    if (len > RECOMP_LIVE_TV_MAX_PAYLOAD || size < TV_WIRE_FRAME_HEAD + (size_t)len) return false;
    memset(out, 0, sizeof *out);
    memcpy(out->kid, body, 8u);
    out->stream_kind = body[8];
    out->flags = body[9];
    out->size = len;
    if (len != 0u) memcpy(out->data, body + TV_WIRE_FRAME_HEAD, len);
    return true;
}

bool recomp_live_tv_decode_notify(const uint8_t *body, size_t size, RecompLiveTvNotify *out)
{
    if (body == NULL || out == NULL || size < TV_WIRE_NOTIFY_BYTES) return false;
    memset(out, 0, sizeof *out);
    memcpy(out->kid, body, 8u);
    out->event = body[8];
    out->value = body[9];
    out->extra = body[10];
    out->xuid = get64be(body + 11u);
    return true;
}
