/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_XMO_QUEUE_H
#define DOA2U_RECOMP_XMO_QUEUE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared Xbox Media Object (XMO) packet queue used by both XVoice
   (xvoice_adapter.c) and DirectSoundStream (dsound_stream_adapter.c). */
enum {
    RECOMP_XMO_MAX_PACKETS = 8u,
    RECOMP_XMO_PKT_SUCCESS = 0u,
    RECOMP_XMO_PKT_PENDING = 1u,
    RECOMP_XMO_PKT_FLUSHED = 3u,
    RECOMP_XMO_S_OK = 0x00000000u,
    RECOMP_XMO_E_FAIL = 0x80004005u,
    RECOMP_XMO_E_INVALIDARG = 0x80070057u,
    RECOMP_XMO_E_OUTOFMEMORY = 0x8007000eu,
};

typedef struct RecompXmoPacket {
    uint32_t buffer_addr;
    uint32_t max_size;
    uint32_t completed_size_addr;
    uint32_t status_addr;
    uint32_t packet_context;
} RecompXmoPacket;

typedef struct RecompXmoCompleted {
    uint32_t buffer_addr;
    uint32_t status;
    uint32_t completed_size;
} RecompXmoCompleted;

typedef struct RecompXmoQueue {
    uint32_t max_packets;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits_per_sample;
    uint32_t callback_addr;
    uint32_t callback_context;
    uint64_t next_tick_ms;
    uint32_t head;
    uint32_t count;
    RecompXmoPacket packets[RECOMP_XMO_MAX_PACKETS];
    uint32_t recent_head;
    uint32_t recent_count;
    RecompXmoCompleted recent[RECOMP_XMO_MAX_PACKETS];
} RecompXmoQueue;

typedef void (*RecompXmoBeforeComplete)(const RecompXmoPacket *pkt, void *user);

void recomp_xmo_parse_waveformat(uint32_t wfx_addr, uint32_t *rate, uint32_t *channels, uint32_t *bits);
void recomp_xmo_init(RecompXmoQueue *q, uint32_t max_packets, uint32_t rate, uint32_t channels,
    uint32_t bits, uint32_t callback_addr, uint32_t callback_context);
uint32_t recomp_xmo_enqueue(RecompXmoQueue *q, uint32_t pkt_addr, RecompXmoPacket *out_pkt);
void recomp_xmo_flush(RecompXmoQueue *q, bool fire_callbacks);
void recomp_xmo_pump(RecompXmoQueue *q, uint64_t now_ms, const bool *active_flag,
    RecompXmoBeforeComplete before_complete, void *user);

#ifdef __cplusplus
}
#endif

#endif
