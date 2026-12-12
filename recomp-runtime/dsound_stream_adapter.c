/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "dsound_stream_adapter.h"

#include "audio_output.h"
#include "dsound_api_adapter.h"
#include "dsound_buffer_adapter.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "live_voice.h"
#include "xmo_queue.h"
#include "xvoice_adapter.h"

#include <stdbool.h>
#include <string.h>

/* Verified retail DOA2.xbe addresses (SHA-256 30d5bd3f...8a0c, base 0x10000). */
enum {
    DSSTREAM_CREATE_ADDR = 0x00366257u,        /* RET 0x8 */
    DSSTREAM_VTABLE_ADDR = 0x0046c1f8u,
    DSSTREAM_ADDREF_ADDR = 0x00363f70u,        /* RET 0x4 */
    DSSTREAM_RELEASE_ADDR = 0x00363fb7u,       /* RET 0x4 */
    DSSTREAM_GETINFO_ADDR = 0x00364005u,       /* RET 0x8 */
    DSSTREAM_GETSTATUS_ADDR = 0x00364104u,     /* RET 0x8 */
    DSSTREAM_PROCESS_ADDR = 0x00364155u,       /* RET 0xc */
    DSSTREAM_DISCONTINUITY_ADDR = 0x0036406cu, /* RET 0x4 */
    DSSTREAM_FLUSH_ADDR = 0x003640b9u,         /* RET 0x4 */
    DSSTREAM_SETHEADROOM_ADDR = 0x0036490au,   /* RET 0x8 */
    DSSTREAM_SETMIXVOL_ADDR = 0x0036490fu,     /* RET 0x8 */
    DSSTREAM_FLUSHEX_ADDR = 0x00364914u,       /* RET 0x10 */
    DSSTREAM_SETMIXBINS_ADDR = 0x00365253u,    /* RET 0x8 */

    DSSTREAM_OBJECT_BYTES = 0x28u,
    DSSTREAM_MAX_STREAMS = RECOMP_AUDIO_OUTPUT_VOICE_STREAM_SLOTS,
    DSSTREAM_MAX_MIXBINS = 8u,

    DSSTREAM_STATUS_READY = 0x00000001u,
    DSSTREAM_STATUS_PLAYING = 0x00010000u,
    DSSTREAM_VOL_MIN = -10000,
};

typedef struct StreamMixBin {
    uint32_t bin;
    int32_t volume_db;
} StreamMixBin;

typedef struct StreamSlot {
    bool active;
    bool hidden_reset;
    uint32_t index;
    uint32_t guest_addr;
    uint32_t ref_count;
    uint32_t headroom;
    uint32_t mixbin_count;
    StreamMixBin mixbins[DSSTREAM_MAX_MIXBINS];
    RecompXmoQueue queue;
} StreamSlot;

static StreamSlot streams[DSSTREAM_MAX_STREAMS];

static StreamSlot *find_stream(uint32_t guest_addr)
{
    if (guest_addr == 0u) return NULL;
    for (unsigned i = 0u; i < DSSTREAM_MAX_STREAMS; ++i) {
        if (streams[i].active && streams[i].guest_addr == guest_addr) return &streams[i];
    }
    return NULL;
}

static uint32_t audio_slot(const StreamSlot *s)
{
    return (uint32_t)RECOMP_AUDIO_OUTPUT_VOICE_SLOT_BASE + s->index;
}

static int32_t effective_volume_db(const StreamSlot *s)
{
    int32_t best = s->mixbin_count == 0u ? 0 : DSSTREAM_VOL_MIN;
    for (uint32_t i = 0u; i < s->mixbin_count; ++i) {
        if (s->mixbins[i].volume_db > best) best = s->mixbins[i].volume_db;
    }
    if (best <= DSSTREAM_VOL_MIN) return DSSTREAM_VOL_MIN;
    /* CDirectSoundVoice::SetHeadroom takes hundredths of a dB, matching dsound_buffer_adapter.c. */
    const int32_t atten = s->headroom > 10000u ? 10000 : (int32_t)s->headroom;
    best -= atten;
    if (best < DSSTREAM_VOL_MIN) best = DSSTREAM_VOL_MIN;
    if (best > 0) best = 0;
    return best;
}

static void load_mixbins(StreamSlot *s, uint32_t mixbins_addr, bool replace_bins)
{
    if (mixbins_addr == 0u) return;
    const uint32_t count = *recomp_memory_u32(mixbins_addr + 0x00u);
    const uint32_t pairs_addr = *recomp_memory_u32(mixbins_addr + 0x04u);
    if (pairs_addr == 0u) return;
    const uint32_t n = count > DSSTREAM_MAX_MIXBINS ? DSSTREAM_MAX_MIXBINS : count;
    if (replace_bins) {
        s->mixbin_count = n;
        for (uint32_t i = 0u; i < n; ++i) {
            s->mixbins[i].bin = *recomp_memory_u32(pairs_addr + i * 8u);
            s->mixbins[i].volume_db = (int32_t)*recomp_memory_u32(pairs_addr + i * 8u + 4u);
        }
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t bin = *recomp_memory_u32(pairs_addr + i * 8u);
        const int32_t vol = (int32_t)*recomp_memory_u32(pairs_addr + i * 8u + 4u);
        bool updated = false;
        for (uint32_t j = 0u; j < s->mixbin_count; ++j) {
            if (s->mixbins[j].bin == bin) {
                s->mixbins[j].volume_db = vol;
                updated = true;
                break;
            }
        }
        if (!updated && s->mixbin_count < DSSTREAM_MAX_MIXBINS) {
            s->mixbins[s->mixbin_count].bin = bin;
            s->mixbins[s->mixbin_count].volume_db = vol;
            ++s->mixbin_count;
        }
    }
}

static void reset_voice_slot(uint32_t slot)
{
    recomp_dsound_output_lock();
    recomp_audio_output_reset_voice(slot);
    recomp_dsound_output_unlock();
}

static void flush_stream(StreamSlot *s)
{
    if (recomp_live_rollback_hidden()) {
        s->hidden_reset = true;
        return;
    }
    s->hidden_reset = false;
    reset_voice_slot(audio_slot(s));
    recomp_xmo_flush(&s->queue, true);
}

static void release_stream(StreamSlot *s)
{
    const uint32_t guest = s->guest_addr;
    const uint32_t slot = audio_slot(s);
    memset(s, 0, sizeof *s);
    if (guest != 0u) {
        recomp_guest_memset(guest, 0, DSSTREAM_OBJECT_BYTES);
        recomp_kernel_free_pool(guest);
    }
    reset_voice_slot(slot);
}

static void create_stream(void)
{
    const uint32_t desc_addr = kernel_arg(1u);
    const uint32_t out_addr = kernel_arg(2u);
    if (out_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    *recomp_memory_u32(out_addr) = 0u;
    if (desc_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }

    StreamSlot *slot = NULL;
    uint32_t idx = 0u;
    for (unsigned i = 0u; i < DSSTREAM_MAX_STREAMS; ++i) {
        if (!streams[i].active) {
            slot = &streams[i];
            idx = i;
            break;
        }
    }
    if (slot == NULL) {
        kernel_return(2u, RECOMP_XMO_E_OUTOFMEMORY);
        return;
    }

    const uint32_t max_packets = *recomp_memory_u32(desc_addr + 0x04u);
    const uint32_t wfx_addr = *recomp_memory_u32(desc_addr + 0x08u);
    const uint32_t callback_addr = *recomp_memory_u32(desc_addr + 0x0cu);
    const uint32_t callback_ctx = *recomp_memory_u32(desc_addr + 0x10u);
    const uint32_t mixbins_addr = *recomp_memory_u32(desc_addr + 0x14u);

    uint32_t rate = 8000u, channels = 1u, bits = 16u;
    recomp_xmo_parse_waveformat(wfx_addr, &rate, &channels, &bits);

    const uint32_t guest = recomp_kernel_allocate_pool(DSSTREAM_OBJECT_BYTES);
    if (guest == 0u) {
        kernel_return(2u, RECOMP_XMO_E_OUTOFMEMORY);
        return;
    }
    recomp_guest_memset(guest, 0, DSSTREAM_OBJECT_BYTES);
    *recomp_memory_u32(guest + 0x00u) = DSSTREAM_VTABLE_ADDR;
    *recomp_memory_u32(guest + 0x08u) = 1u;

    memset(slot, 0, sizeof *slot);
    slot->active = true;
    slot->index = idx;
    slot->guest_addr = guest;
    slot->ref_count = 1u;
    recomp_xmo_init(&slot->queue, max_packets, rate, channels, bits, callback_addr, callback_ctx);
    load_mixbins(slot, mixbins_addr, true);

    *recomp_memory_u32(out_addr) = guest;
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void stream_addref(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    const uint32_t count = s != NULL ? ++s->ref_count : 0u;
    if (s != NULL) *recomp_memory_u32(s->guest_addr + 0x08u) = count;
    kernel_return(1u, count);
}

static void stream_release(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(1u, 0u);
        return;
    }
    const uint32_t count = s->ref_count > 0u ? --s->ref_count : 0u;
    if (count == 0u) release_stream(s);
    else *recomp_memory_u32(s->guest_addr + 0x08u) = count;
    kernel_return(1u, count);
}

static void stream_getinfo(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    const uint32_t info_addr = kernel_arg(2u);
    if (s == NULL || info_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    *recomp_memory_u32(info_addr + 0x00u) = 0x03u;
    *recomp_memory_u32(info_addr + 0x04u) = 0x140u;
    *recomp_memory_u32(info_addr + 0x08u) = 0u;
    *recomp_memory_u32(info_addr + 0x0cu) = 0x140u;
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void stream_getstatus(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    const uint32_t status_addr = kernel_arg(2u);
    if (s == NULL || status_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    uint32_t flags = 0u;
    if (s->queue.count < s->queue.max_packets) flags |= DSSTREAM_STATUS_READY;
    /* A frame run again after a rewind never reports PLAYING: the pump stands
       still then, so XHV's wait for a stream to drain (0x2c40f8, reached when a
       player joins mid-fight) would spin forever. The live run already waited. */
    if (s->queue.count > 0u && !recomp_live_rollback_hidden()) flags |= DSSTREAM_STATUS_PLAYING;
    *recomp_memory_u32(status_addr) = flags;
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void stream_process(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(3u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    RecompXmoPacket pkt;
    const uint32_t hr = recomp_xmo_enqueue(&s->queue, kernel_arg(2u), &pkt);
    if (hr != RECOMP_XMO_S_OK) {
        kernel_return(3u, hr);
        return;
    }
    const int32_t vol = effective_volume_db(s);
    if (recomp_live_rollback_hidden()) {
        /* A later replayed Process after a replayed FlushEx means audio resumed
           post-flush, so drop the pending reset instead of wiping live PCM. */
        s->hidden_reset = false;
    } else {
        if (s->hidden_reset) {
            s->hidden_reset = false;
            reset_voice_slot(audio_slot(s));
        }
        /* The voice settings preview plays the host's Opus copy instead (live_voice.c).
           Only the XHV library (0x2c42d2) creates streams, so this is all voice. */
        if (vol > DSSTREAM_VOL_MIN && !recomp_live_voice_preview_active() && !recomp_voice_output_off()) {
            const uint8_t *pcm = recomp_memory(pkt.buffer_addr, pkt.max_size);
            recomp_dsound_output_lock();
            recomp_audio_output_submit(audio_slot(s), pcm, pkt.max_size,
                s->queue.sample_rate, s->queue.channels, s->queue.bits_per_sample, vol);
            recomp_dsound_output_unlock();
        }
    }
    kernel_return(3u, RECOMP_XMO_S_OK);
}

static void stream_discontinuity(void)
{
    kernel_return(1u, find_stream(kernel_arg(1u)) != NULL ? RECOMP_XMO_S_OK : RECOMP_XMO_E_INVALIDARG);
}

static void stream_flush(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(1u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    flush_stream(s);
    kernel_return(1u, RECOMP_XMO_S_OK);
}

static void stream_flush_ex(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(4u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    flush_stream(s);
    kernel_return(4u, RECOMP_XMO_S_OK);
}

static void stream_set_headroom(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    s->headroom = kernel_arg(2u);
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void stream_set_mixbins(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    load_mixbins(s, kernel_arg(2u), true);
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void stream_set_mixbin_volumes(void)
{
    StreamSlot *s = find_stream(kernel_arg(1u));
    if (s == NULL) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    load_mixbins(s, kernel_arg(2u), false);
    kernel_return(2u, RECOMP_XMO_S_OK);
}

void recomp_dsound_streams_pump(uint64_t now_ms)
{
    const bool hidden = recomp_live_rollback_hidden();
    for (unsigned i = 0u; i < DSSTREAM_MAX_STREAMS; ++i) {
        StreamSlot *s = &streams[i];
        if (!s->active) continue;
        if (!hidden && s->hidden_reset) {
            s->hidden_reset = false;
            reset_voice_slot(audio_slot(s));
        }
        recomp_xmo_pump(&s->queue, now_ms, &s->active, NULL, NULL);
    }
}

void recomp_dsound_streams_reset(void)
{
    for (unsigned i = 0u; i < DSSTREAM_MAX_STREAMS; ++i) {
        if (streams[i].active) release_stream(&streams[i]);
    }
}

RecompFunction recomp_dsound_stream_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case DSSTREAM_CREATE_ADDR: return create_stream;
    case DSSTREAM_ADDREF_ADDR: return stream_addref;
    case DSSTREAM_RELEASE_ADDR: return stream_release;
    case DSSTREAM_GETINFO_ADDR: return stream_getinfo;
    case DSSTREAM_GETSTATUS_ADDR: return stream_getstatus;
    case DSSTREAM_PROCESS_ADDR: return stream_process;
    case DSSTREAM_DISCONTINUITY_ADDR: return stream_discontinuity;
    case DSSTREAM_FLUSH_ADDR: return stream_flush;
    case DSSTREAM_SETHEADROOM_ADDR: return stream_set_headroom;
    case DSSTREAM_SETMIXVOL_ADDR: return stream_set_mixbin_volumes;
    case DSSTREAM_FLUSHEX_ADDR: return stream_flush_ex;
    case DSSTREAM_SETMIXBINS_ADDR: return stream_set_mixbins;
    default: return NULL;
    }
}
