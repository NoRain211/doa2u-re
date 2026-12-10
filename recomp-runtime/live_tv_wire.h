/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_TV_WIRE_H
#define DOA2U_RECOMP_LIVE_TV_WIRE_H

/* Pure big-endian wire codec for DOA TV matchmaker packets (kinds 38..46,
   tools/matchmaker_tv.py). Kept stateless and decoupled from LiveClient so
   live_client.c stays focused on request/heartbeat orchestration. */
#include "live_backend.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Encoders return the encoded byte length, or 0 on invalid/oversized input or
   insufficient capacity (never silently truncating). */
size_t recomp_live_tv_encode_lobby_state(uint8_t *packet, size_t capacity, uint32_t request_id,
    const RecompLiveTvState *state);
size_t recomp_live_tv_encode_publish(uint8_t *packet, size_t capacity, const uint8_t kid[8],
    uint8_t stream_kind, const uint8_t *payload, uint16_t payload_size);
size_t recomp_live_tv_encode_score(uint8_t *packet, size_t capacity, uint32_t request_id,
    const uint8_t kid[8], const RecompLiveTvScore *score);

/* Decoders return false on malformed/truncated packets.
   - decode_row: returns true without writing *out when *hresult != 0 or *total == 0;
     a scoreboard after the attributes sets out->has_score.
   - decode_status: accepts 8-byte failing-HRESULT replies (zeroing *out) as well
     as full 21-byte status replies. */
bool recomp_live_tv_decode_row(const uint8_t *body, size_t size, uint32_t *request_id,
    uint32_t *hresult, uint8_t *index, uint8_t *total, RecompLiveTvRow *out);
bool recomp_live_tv_decode_status(const uint8_t *body, size_t size, uint32_t *request_id,
    uint32_t *hresult, RecompLiveTvStatus *out);
bool recomp_live_tv_decode_state(const uint8_t *body, size_t size, RecompLiveTvState *out);
bool recomp_live_tv_decode_frame(const uint8_t *body, size_t size, RecompLiveTvFrame *out);
bool recomp_live_tv_decode_notify(const uint8_t *body, size_t size, RecompLiveTvNotify *out);

#ifdef __cplusplus
}
#endif

#endif
