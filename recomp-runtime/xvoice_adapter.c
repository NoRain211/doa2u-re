/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "xvoice_adapter.h"

#include "audio_output.h"
#include "dsound_buffer_adapter.h"
#include "input_adapter.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "live_voice.h"
#include "voice_capture.h"
#include "xmo_queue.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Verified retail DOA2.xbe addresses (SHA-256 30d5bd3f...8a0c, base 0x10000). */
enum {
    XVOICE_CREATE_ADDR = 0x003c1007u,    /* stdcall 5 args (RET 0x14) */
    XVOICE_CREATE_EX_ADDR = 0x003c123eu, /* stdcall 7 args (RET 0x1c) */
    XVOICE_VTABLE_ADDR = 0x0046c30cu,
    XVOICE_ADDREF_ADDR = 0x003c068au,        /* RET 0x4 */
    XVOICE_RELEASE_ADDR = 0x003c13d7u,       /* RET 0x4 */
    XVOICE_GETINFO_ADDR = 0x003c06a6u,       /* RET 0x8 */
    XVOICE_GETSTATUS_ADDR = 0x003c06feu,     /* RET 0x8 */
    XVOICE_PROCESS_ADDR = 0x003c0f72u,       /* RET 0xc */
    XVOICE_DISCONTINUITY_ADDR = 0x003c06f9u, /* RET 0x4 */
    XVOICE_FLUSH_ADDR = 0x003c06f1u,         /* RET 0x4 */

    XVOICE_TYPE_MIC = 0x003b8594u,
    XVOICE_TYPE_HEADPHONE = 0x003b85a0u,
    XVOICE_TYPE_HIFI_MIC = 0x003b85acu,

    XVOICE_OBJECT_BYTES = 0x1cu,
    XVOICE_MAX_OBJECTS = 8u,
    XVOICE_HEADPHONE_SLOT_BASE =
        RECOMP_AUDIO_OUTPUT_VOICE_SLOT_BASE + RECOMP_AUDIO_OUTPUT_VOICE_STREAM_SLOTS,
    XVOICE_DEFAULT_PACKET_BYTES = 0x280u, /* 20 ms at 16 kHz mono 16-bit */

    XMO_STATUS_ACCEPT_INPUT = 1u,
    XMO_STATUS_ACCEPT_OUTPUT = 2u,
    XVOICE_E_NOT_CONNECTED = 0x8007048fu,
};

/* Online Settings' VOICE OUTPUT row (voice_settings page, built by
   0x79a90). Its choice list at 0x679860 holds a count, a value-to-slot map
   at +4, a slot-to-value map at +0x1d, and text ID arrays at +0x3c (the row
   draw, 0x7dd80) and +0x40 (0x77de0), both 0x414064 = {XBOX COMMUNICATOR,
   SPEAKER}. live_voice_settings_update (0x2b1e90) steps the profile byte
   0x7ef8e0 + 0xabf5 (saved in ups.dat) with menu_wrap_index (0x2ac340, cdecl
   byte *, dir, lo, hi) and applies it with voicemail_set_speaker (0x2a6a50,
   cdecl value), which writes g_voice_output (0xf24b08) and routes each
   talker (remote_talker_apply_routing 0x2a65c0: 0 headset, else speaker). */
enum {
    VOICE_OUTPUT_CHOICES = 0x00679860u,
    VOICE_OUTPUT_RETAIL_TEXT = 0x00414064u,
    VOICE_OUTPUT_PROFILE = 0x007fa4d5u,
    VOICE_OUTPUT_SPEAKER = 1u,
    VOICE_OUTPUT_OFF = 2u,
    TEXT_OFF = 0x269u,
    TEXT_XBOX_COMMUNICATOR = 0x27bu,
    TEXT_SPEAKER = 0x27cu,
};

extern void sub_00079A90(void);
extern void sub_002A6A50(void);
extern void sub_002AC340(void);

typedef struct XvoiceObject {
    bool active;
    bool is_mic;
    uint32_t port;
    uint32_t guest_addr;
    uint32_t ref_count;
    RecompXmoQueue queue;
} XvoiceObject;

static XvoiceObject objects[XVOICE_MAX_OBJECTS];
static unsigned active_mics;
static bool mic_capture_open;
static bool mute_key_was_down;

bool recomp_voice_output_off(void)
{
    return !recomp_voice_capture_enabled() || *recomp_memory(VOICE_OUTPUT_PROFILE, 1u) == VOICE_OUTPUT_OFF;
}

/* The microphone stays open while a mic XMO exists and voice is on. */
static void sync_mic_capture(void)
{
    const bool want = active_mics > 0u && !recomp_voice_output_off();
    if (want == mic_capture_open) return;
    mic_capture_open = want;
    if (!want) {
        recomp_voice_capture_close();
        return;
    }
    for (unsigned i = 0u; i < XVOICE_MAX_OBJECTS; ++i) {
        const XvoiceObject *obj = &objects[i];
        if (!obj->active || !obj->is_mic) continue;
        (void)recomp_voice_capture_open(obj->queue.sample_rate, obj->queue.channels, obj->queue.bits_per_sample);
        return;
    }
}

static XvoiceObject *find_object(uint32_t guest_addr)
{
    if (guest_addr == 0u) return NULL;
    for (unsigned i = 0u; i < XVOICE_MAX_OBJECTS; ++i) {
        if (objects[i].active && objects[i].guest_addr == guest_addr) return &objects[i];
    }
    return NULL;
}

static uint32_t headphone_slot(const XvoiceObject *obj)
{
    return (uint32_t)XVOICE_HEADPHONE_SLOT_BASE + (obj->port & 3u);
}

static void release_object(XvoiceObject *obj)
{
    const uint32_t guest = obj->guest_addr;
    const bool was_mic = obj->is_mic;
    const uint32_t slot = headphone_slot(obj);
    /* Clear slot before freeing so callbacks cannot re-enter a dying XMO. */
    memset(obj, 0, sizeof *obj);
    if (guest != 0u) {
        recomp_guest_memset(guest, 0, XVOICE_OBJECT_BYTES);
        recomp_kernel_free_pool(guest);
    }
    if (was_mic && active_mics > 0u) {
        --active_mics;
        sync_mic_capture();
    } else if (!was_mic) {
        recomp_dsound_output_lock();
        recomp_audio_output_reset_voice(slot);
        recomp_dsound_output_unlock();
    }
}

static uint32_t create_xmo(uint32_t type, uint32_t port, uint32_t max_packets, uint32_t format_addr,
    uint32_t callback_addr, uint32_t callback_context, uint32_t out_addr)
{
    if (out_addr == 0u) return RECOMP_XMO_E_INVALIDARG;
    *recomp_memory_u32(out_addr) = 0u;
    if (!recomp_voice_capture_enabled()) return XVOICE_E_NOT_CONNECTED;
    const bool is_mic = type == XVOICE_TYPE_MIC || type == XVOICE_TYPE_HIFI_MIC;
    const bool is_hp = type == XVOICE_TYPE_HEADPHONE;
    if (!is_mic && !is_hp) return RECOMP_XMO_E_INVALIDARG;
    if (port >= 4u || (recomp_input_adapter_voice_mask() & (1u << port)) == 0u) return XVOICE_E_NOT_CONNECTED;

    XvoiceObject *slot = NULL;
    for (unsigned i = 0u; i < XVOICE_MAX_OBJECTS; ++i) {
        if (!objects[i].active) {
            slot = &objects[i];
            break;
        }
    }
    if (slot == NULL) return RECOMP_XMO_E_OUTOFMEMORY;

    uint32_t rate = 16000u, channels = 1u, bits = 16u;
    recomp_xmo_parse_waveformat(format_addr, &rate, &channels, &bits);

    const uint32_t guest = recomp_kernel_allocate_pool(XVOICE_OBJECT_BYTES);
    if (guest == 0u) return RECOMP_XMO_E_OUTOFMEMORY;
    recomp_guest_memset(guest, 0, XVOICE_OBJECT_BYTES);
    *recomp_memory_u32(guest + 0x00u) = XVOICE_VTABLE_ADDR;
    *recomp_memory_u32(guest + 0x0cu) = 1u;
    *recomp_memory_u32(guest + 0x10u) = callback_addr;
    *recomp_memory_u32(guest + 0x14u) = callback_context;

    memset(slot, 0, sizeof *slot);
    slot->active = true;
    slot->is_mic = is_mic;
    slot->port = port;
    slot->guest_addr = guest;
    slot->ref_count = 1u;
    recomp_xmo_init(&slot->queue, max_packets, rate, channels, bits, callback_addr, callback_context);

    if (is_mic) {
        ++active_mics;
        sync_mic_capture();
    }
    *recomp_memory_u32(out_addr) = guest;
    return RECOMP_XMO_S_OK;
}

static void xvoice_create(void)
{
    kernel_return(5u, create_xmo(kernel_arg(1u), kernel_arg(2u), kernel_arg(3u),
        kernel_arg(4u), 0u, 0u, kernel_arg(5u)));
}

static void xvoice_create_ex(void)
{
    kernel_return(7u, create_xmo(kernel_arg(1u), kernel_arg(2u), kernel_arg(3u),
        kernel_arg(4u), kernel_arg(5u), kernel_arg(6u), kernel_arg(7u)));
}

static void xvoice_addref(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    const uint32_t count = obj != NULL ? ++obj->ref_count : 0u;
    if (obj != NULL) *recomp_memory_u32(obj->guest_addr + 0x0cu) = count;
    kernel_return(1u, count);
}

static void xvoice_release(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    if (obj == NULL) {
        kernel_return(1u, 0u);
        return;
    }
    const uint32_t count = obj->ref_count > 0u ? --obj->ref_count : 0u;
    if (count == 0u) release_object(obj);
    else *recomp_memory_u32(obj->guest_addr + 0x0cu) = count;
    kernel_return(1u, count);
}

static void xvoice_getinfo(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    const uint32_t info_addr = kernel_arg(2u);
    if (obj == NULL || info_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    /* XMEDIAINFO: dwFlags, dwInputSize, dwOutputSize, dwMaxLookahead. */
    *recomp_memory_u32(info_addr + 0x00u) = 0x03u;
    *recomp_memory_u32(info_addr + 0x04u) = obj->is_mic ? 0u : XVOICE_DEFAULT_PACKET_BYTES;
    *recomp_memory_u32(info_addr + 0x08u) = obj->is_mic ? XVOICE_DEFAULT_PACKET_BYTES : 0u;
    *recomp_memory_u32(info_addr + 0x0cu) = XVOICE_DEFAULT_PACKET_BYTES;
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void xvoice_getstatus(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    const uint32_t status_addr = kernel_arg(2u);
    if (obj == NULL || status_addr == 0u) {
        kernel_return(2u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    uint32_t flags = 0u;
    if (obj->queue.count < obj->queue.max_packets)
        flags = obj->is_mic ? XMO_STATUS_ACCEPT_OUTPUT : XMO_STATUS_ACCEPT_INPUT;
    *recomp_memory_u32(status_addr) = flags;
    kernel_return(2u, RECOMP_XMO_S_OK);
}

static void xvoice_process(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    const uint32_t pkt_addr = obj != NULL ? (obj->is_mic ? kernel_arg(3u) : kernel_arg(2u)) : 0u;
    if (obj == NULL) {
        kernel_return(3u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    RecompXmoPacket pkt;
    const uint32_t hr = recomp_xmo_enqueue(&obj->queue, pkt_addr, &pkt);
    /* The voice settings preview plays the host's Opus copy instead (live_voice.c). */
    if (hr == RECOMP_XMO_S_OK && !obj->is_mic && !recomp_live_rollback_hidden() &&
        !recomp_live_voice_preview_active() && !recomp_voice_output_off()) {
        const uint8_t *pcm = recomp_memory(pkt.buffer_addr, pkt.max_size);
        recomp_dsound_output_lock();
        recomp_audio_output_submit(headphone_slot(obj), pcm, pkt.max_size,
            obj->queue.sample_rate, obj->queue.channels, obj->queue.bits_per_sample, 0);
        recomp_dsound_output_unlock();
    }
    kernel_return(3u, hr);
}

static void xvoice_discontinuity(void)
{
    kernel_return(1u, find_object(kernel_arg(1u)) != NULL ? RECOMP_XMO_S_OK : RECOMP_XMO_E_INVALIDARG);
}

static void xvoice_flush(void)
{
    XvoiceObject *obj = find_object(kernel_arg(1u));
    if (obj == NULL) {
        kernel_return(1u, RECOMP_XMO_E_INVALIDARG);
        return;
    }
    if (!obj->is_mic && !recomp_live_rollback_hidden()) {
        recomp_dsound_output_lock();
        recomp_audio_output_reset_voice(headphone_slot(obj));
        recomp_dsound_output_unlock();
    }
    recomp_xmo_flush(&obj->queue, true);
    kernel_return(1u, RECOMP_XMO_S_OK);
}

static void fill_mic_packet(const RecompXmoPacket *pkt, void *user)
{
    const XvoiceObject *obj = (const XvoiceObject *)user;
    if (!obj->is_mic) return;
    uint8_t *dst = recomp_memory(pkt->buffer_addr, pkt->max_size);
    if (recomp_voice_output_off()) memset(dst, 0, pkt->max_size);
    else (void)recomp_voice_capture_read(dst, pkt->max_size);
}

void recomp_xvoice_pump(uint64_t now_ms)
{
    sync_mic_capture(); /* Voice Output or Voice Chat may have changed */
    bool mic_pending = false;
    for (unsigned i = 0u; i < XVOICE_MAX_OBJECTS; ++i) {
        XvoiceObject *obj = &objects[i];
        if (!obj->active) continue;
        if (obj->is_mic && obj->queue.count > 0u) mic_pending = true;
        recomp_xmo_pump(&obj->queue, now_ms, &obj->active, fill_mic_packet, obj);
    }
    if (!recomp_live_rollback_hidden() && active_mics > 0u && !mic_pending) recomp_voice_capture_trim();
}

void recomp_xvoice_poll_mute_key(bool key_down, bool text_wanted)
{
    if (key_down && !mute_key_was_down && !text_wanted) {
        const bool muted = !recomp_voice_capture_muted();
        recomp_voice_capture_set_muted(muted);
        fprintf(stderr, "recomp voice: microphone %s\n", muted ? "muted" : "unmuted");
    }
    mute_key_was_down = key_down;
}

void recomp_xvoice_reset(void)
{
    for (unsigned i = 0u; i < XVOICE_MAX_OBJECTS; ++i) {
        if (objects[i].active) release_object(&objects[i]);
    }
    active_mics = 0u;
    mic_capture_open = false;
    mute_key_was_down = false;
    recomp_voice_capture_close();
}

/* Gives VOICE OUTPUT a third choice, OFF (text 0x269, already localized),
   once per boot: the list sits in the image's data, which a reboot reloads.
   The custom voice mask page (0x79c30) also hands this list to its PITCH
   SCALE slider, with values up to 100 that already index past it. */
static void voice_output_add_off(void)
{
    const uint32_t list = VOICE_OUTPUT_CHOICES;
    if (*recomp_memory_u32(list + 0x3cu) != VOICE_OUTPUT_RETAIL_TEXT) return;
    const uint32_t text = recomp_kernel_allocate_pool(12u);
    if (text == 0u) return;
    *recomp_memory_u32(text + 0u) = TEXT_XBOX_COMMUNICATOR;
    *recomp_memory_u32(text + 4u) = TEXT_SPEAKER;
    *recomp_memory_u32(text + 8u) = TEXT_OFF;
    *recomp_memory(list, 1u) = 3u;
    *recomp_memory(list + 0x04u + VOICE_OUTPUT_OFF, 1u) = VOICE_OUTPUT_OFF;
    *recomp_memory(list + 0x1du + VOICE_OUTPUT_OFF, 1u) = VOICE_OUTPUT_OFF;
    *recomp_memory_u32(list + 0x3cu) = text;
    *recomp_memory_u32(list + 0x40u) = text;
}

/* 0x79a90 builds the voice_settings page (thiscall, ret 0). */
static void voice_settings_build(void)
{
    voice_output_add_off();
    sub_00079A90();
}

/* menu_wrap_index wraps the VOICE OUTPUT byte over 0..1; it wraps over 0..2. */
static void menu_wrap_index(void)
{
    const uint32_t esp = recomp_runtime.registers.esp;
    if (*recomp_memory_u32(esp + 4u) == VOICE_OUTPUT_PROFILE && *recomp_memory_u32(esp + 12u) == 0u &&
        *recomp_memory_u32(esp + 16u) == VOICE_OUTPUT_SPEAKER)
        *recomp_memory_u32(esp + 16u) = VOICE_OUTPUT_OFF;
    sub_002AC340();
}

/* The game applies OFF as SPEAKER, so its XHV calls (voicemail_start_play
   0x2a6c90 also hands g_voice_output to XHV) only ever see 0 or 1; the host
   then silences every voice output (recomp_voice_output_off). Also patches
   0x679860 here so readers running before voice_settings_build see OFF. */
static void voicemail_set_speaker(void)
{
    voice_output_add_off();
    uint32_t *value = recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    if (*value == VOICE_OUTPUT_OFF) *value = VOICE_OUTPUT_SPEAKER;
    sub_002A6A50();
}

RecompFunction recomp_xvoice_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case XVOICE_CREATE_ADDR: return xvoice_create;
    case XVOICE_CREATE_EX_ADDR: return xvoice_create_ex;
    case XVOICE_ADDREF_ADDR: return xvoice_addref;
    case XVOICE_RELEASE_ADDR: return xvoice_release;
    case XVOICE_GETINFO_ADDR: return xvoice_getinfo;
    case XVOICE_GETSTATUS_ADDR: return xvoice_getstatus;
    case XVOICE_PROCESS_ADDR: return xvoice_process;
    case XVOICE_DISCONTINUITY_ADDR: return xvoice_discontinuity;
    case XVOICE_FLUSH_ADDR: return xvoice_flush;
    case 0x00079a90u: return voice_settings_build;
    case 0x002ac340u: return menu_wrap_index;
    case 0x002a6a50u: return voicemail_set_speaker;
    default: return NULL;
    }
}
