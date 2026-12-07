/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "xmo_queue.h"

#include "kernel_abi.h"
#include "live_session.h"

#include <string.h>

static uint32_t packet_duration_ms(const RecompXmoQueue *q, uint32_t bytes)
{
    const uint32_t bps = q->sample_rate * q->channels * (q->bits_per_sample / 8u);
    if (bps == 0u || bytes == 0u) return 20u;
    const uint32_t ms = (uint32_t)(((uint64_t)bytes * 1000u) / bps);
    return ms == 0u ? 1u : ms;
}

static void complete_packet(uint32_t callback_addr, uint32_t callback_context,
    const RecompXmoPacket *pkt, uint32_t status, uint32_t completed)
{
    if (pkt->completed_size_addr != 0u) *recomp_memory_u32(pkt->completed_size_addr) = completed;
    if (pkt->status_addr != 0u) *recomp_memory_u32(pkt->status_addr) = status;
    if (callback_addr != 0u) {
        const uint32_t args[3] = {callback_context, pkt->packet_context, status};
        kernel_call_guest(callback_addr, args, 3u);
    }
}

void recomp_xmo_parse_waveformat(uint32_t wfx_addr, uint32_t *rate, uint32_t *channels, uint32_t *bits)
{
    if (wfx_addr == 0u) return;
    const uint16_t ch = *recomp_memory_u16(wfx_addr + 2u);
    const uint32_t hz = *recomp_memory_u32(wfx_addr + 4u);
    const uint16_t bps = *recomp_memory_u16(wfx_addr + 14u);
    if (ch != 0u) *channels = ch;
    if (hz != 0u) *rate = hz;
    if (bps != 0u) *bits = bps;
}

void recomp_xmo_init(RecompXmoQueue *q, uint32_t max_packets, uint32_t rate, uint32_t channels,
    uint32_t bits, uint32_t callback_addr, uint32_t callback_context)
{
    memset(q, 0, sizeof *q);
    q->max_packets = max_packets == 0u ? 2u
        : (max_packets > RECOMP_XMO_MAX_PACKETS ? RECOMP_XMO_MAX_PACKETS : max_packets);
    q->sample_rate = rate;
    q->channels = channels;
    q->bits_per_sample = bits;
    q->callback_addr = callback_addr;
    q->callback_context = callback_context;
}

static void record_completed(RecompXmoQueue *q, uint32_t buffer_addr, uint32_t status, uint32_t completed)
{
    uint32_t slot;
    if (q->recent_count < RECOMP_XMO_MAX_PACKETS) {
        slot = (q->recent_head + q->recent_count++) % RECOMP_XMO_MAX_PACKETS;
    } else {
        slot = q->recent_head;
        q->recent_head = (q->recent_head + 1u) % RECOMP_XMO_MAX_PACKETS;
    }
    q->recent[slot].buffer_addr = buffer_addr;
    q->recent[slot].status = status;
    q->recent[slot].completed_size = completed;
}

static const RecompXmoCompleted *find_recent(const RecompXmoQueue *q, uint32_t buffer_addr)
{
    for (uint32_t i = q->recent_count; i > 0u; --i) {
        const RecompXmoCompleted *entry = &q->recent[(q->recent_head + i - 1u) % RECOMP_XMO_MAX_PACKETS];
        if (entry->buffer_addr == buffer_addr) return entry;
    }
    return NULL;
}

uint32_t recomp_xmo_enqueue(RecompXmoQueue *q, uint32_t pkt_addr, RecompXmoPacket *out_pkt)
{
    if (pkt_addr == 0u) return RECOMP_XMO_E_INVALIDARG;
    const bool hidden = recomp_live_rollback_hidden();
    RecompXmoPacket pkt;
    pkt.buffer_addr = *recomp_memory_u32(pkt_addr + 0x00u);
    pkt.max_size = *recomp_memory_u32(pkt_addr + 0x04u);
    pkt.completed_size_addr = *recomp_memory_u32(pkt_addr + 0x08u);
    pkt.status_addr = *recomp_memory_u32(pkt_addr + 0x0cu);
    pkt.packet_context = *recomp_memory_u32(pkt_addr + 0x10u);
    if (pkt.buffer_addr == 0u || pkt.max_size == 0u) return RECOMP_XMO_E_INVALIDARG;
    if (out_pkt != NULL) *out_pkt = pkt;
    /* Hidden rollback reruns replay frames whose live Process() already ran:
       match live queue/completion state without duplicating host packets or
       forging SUCCESS for buffers that were never queued live. */
    if (hidden) {
        for (uint32_t i = 0u; i < q->count; ++i) {
            if (q->packets[(q->head + i) % RECOMP_XMO_MAX_PACKETS].buffer_addr == pkt.buffer_addr) {
                if (pkt.status_addr != 0u) *recomp_memory_u32(pkt.status_addr) = RECOMP_XMO_PKT_PENDING;
                return RECOMP_XMO_S_OK;
            }
        }
        const RecompXmoCompleted *done = find_recent(q, pkt.buffer_addr);
        if (done != NULL) {
            if (pkt.completed_size_addr != 0u) *recomp_memory_u32(pkt.completed_size_addr) = done->completed_size;
            if (pkt.status_addr != 0u) *recomp_memory_u32(pkt.status_addr) = done->status;
            return RECOMP_XMO_S_OK;
        }
        if (q->count >= q->max_packets) return RECOMP_XMO_E_FAIL;
        if (pkt.status_addr != 0u) *recomp_memory_u32(pkt.status_addr) = RECOMP_XMO_PKT_PENDING;
        return RECOMP_XMO_S_OK;
    }
    if (q->count >= q->max_packets) return RECOMP_XMO_E_FAIL;
    if (pkt.status_addr != 0u) *recomp_memory_u32(pkt.status_addr) = RECOMP_XMO_PKT_PENDING;
    const uint32_t tail = (q->head + q->count++) % RECOMP_XMO_MAX_PACKETS;
    q->packets[tail] = pkt;
    return RECOMP_XMO_S_OK;
}

void recomp_xmo_flush(RecompXmoQueue *q, bool fire_callbacks)
{
    if (recomp_live_rollback_hidden()) return;
    /* Snapshot and clear before invoking guest callbacks so re-entrant Process()
       or Release() calls cannot loop forever or read freed slot state. */
    RecompXmoPacket pending[RECOMP_XMO_MAX_PACKETS];
    const uint32_t n = q->count;
    const uint32_t callback_addr = q->callback_addr;
    const uint32_t callback_context = q->callback_context;
    for (uint32_t i = 0u; i < n; ++i) {
        pending[i] = q->packets[(q->head + i) % RECOMP_XMO_MAX_PACKETS];
        record_completed(q, pending[i].buffer_addr, RECOMP_XMO_PKT_FLUSHED, 0u);
    }
    q->head = 0u;
    q->count = 0u;
    q->next_tick_ms = 0u;
    if (!fire_callbacks) return;
    for (uint32_t i = 0u; i < n; ++i)
        complete_packet(callback_addr, callback_context, &pending[i], RECOMP_XMO_PKT_FLUSHED, 0u);
}

void recomp_xmo_pump(RecompXmoQueue *q, uint64_t now_ms, const bool *active_flag,
    RecompXmoBeforeComplete before_complete, void *user)
{
    if (recomp_live_rollback_hidden()) return;
    if (q->count == 0u) {
        q->next_tick_ms = 0u;
        return;
    }
    if (q->next_tick_ms == 0u) {
        q->next_tick_ms = now_ms + packet_duration_ms(q, q->packets[q->head].max_size);
        return;
    }
    /* Bound completions per pump so a frame hitch cannot stall in callbacks. */
    for (unsigned done = 0u; done < 2u && *active_flag && q->count > 0u && now_ms >= q->next_tick_ms; ++done) {
        const RecompXmoPacket pkt = q->packets[q->head];
        q->head = (q->head + 1u) % RECOMP_XMO_MAX_PACKETS;
        --q->count;
        const uint32_t dur = packet_duration_ms(q, pkt.max_size);
        q->next_tick_ms = q->count == 0u ? 0u : q->next_tick_ms + dur;
        if (q->next_tick_ms != 0u && now_ms > q->next_tick_ms + 100u) q->next_tick_ms = now_ms + dur;
        const uint32_t cb = q->callback_addr;
        const uint32_t ctx = q->callback_context;
        record_completed(q, pkt.buffer_addr, RECOMP_XMO_PKT_SUCCESS, pkt.max_size);
        if (before_complete != NULL) before_complete(&pkt, user);
        complete_packet(cb, ctx, &pkt, RECOMP_XMO_PKT_SUCCESS, pkt.max_size);
    }
}
