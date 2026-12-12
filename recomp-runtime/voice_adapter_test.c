/* SPDX-License-Identifier: GPL-3.0-or-later */
/* End-to-end unit test for virtual Xbox Communicator, XVoice Media Objects,
   DirectSoundStream playback into audio_output slots, and Online Settings'
   VOICE OUTPUT OFF. */
#include "audio_output.h"
#include "dsound_buffer_adapter.h"
#include "dsound_stream_adapter.h"
#include "input_adapter.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "voice_capture.h"
#include "xvoice_adapter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

static uint8_t ram[0x800000u]; /* up to the profile's VOICE OUTPUT byte, 0x7fa4d5 */
static uint32_t pool_cursor = 0x20000u;
static bool rollback_hidden;
static int failures;

static void check(const char *name, bool ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL voice_adapter: %s\n", name);
        ++failures;
    }
}

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address > sizeof ram || width > sizeof ram - address) abort();
    return ram + address;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

void recomp_guest_memset(uint32_t address, int value, size_t size)
{
    memset(recomp_memory(address, size), value, size);
}

uint32_t recomp_kernel_allocate_pool(uint32_t size)
{
    const uint32_t addr = (pool_cursor + 3u) & ~3u;
    pool_cursor = addr + size;
    return addr;
}

void recomp_kernel_free_pool(uint32_t address) { (void)address; }
void recomp_dsound_output_lock(void) {}
void recomp_dsound_output_unlock(void) {}
bool recomp_live_rollback_hidden(void) { return rollback_hidden; }
static bool preview_active;
bool recomp_live_voice_preview_active(void) { return preview_active; }
void recomp_stop(int code, const char *format, ...) { (void)code; (void)format; abort(); }
RecompFunction recomp_kernel_thread(uint32_t ordinal) { (void)ordinal; abort(); }

/* Track guest callback invocations, with optional re-entrant hook for flush tests. */
static struct {
    uint32_t address;
    uint32_t arg0, arg1, arg2;
} cb_log[16];
static unsigned cb_count;
static void (*cb_reenter)(void);

void recomp_dispatch_indirect_site(uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    (void)saved_esp;
    (void)member;
    (void)line;
    if (cb_count < 16u) {
        cb_log[cb_count].address = address;
        cb_log[cb_count].arg0 = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
        cb_log[cb_count].arg1 = *recomp_memory_u32(recomp_runtime.registers.esp + 8u);
        cb_log[cb_count].arg2 = *recomp_memory_u32(recomp_runtime.registers.esp + 12u);
        ++cb_count;
    }
    /* stdcall 3-arg callback cleans 12 bytes + return address. */
    recomp_runtime.registers.esp += 16u;
    if (cb_reenter != NULL) {
        void (*hook)(void) = cb_reenter;
        cb_reenter = NULL;
        hook();
    }
}

/* Track audio_output voice submissions and resets. */
static unsigned submit_count, reset_count;
static uint32_t last_slot, last_bytes, last_rate, last_ch, last_bits;
static int32_t last_vol_db;
static uint8_t last_pcm[640];

void recomp_audio_output_submit(uint32_t slot, const uint8_t *pcm, uint32_t bytes,
    uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample, int32_t volume_hundredth_db)
{
    ++submit_count;
    last_slot = slot;
    last_bytes = bytes;
    last_rate = sample_rate;
    last_ch = channels;
    last_bits = bits_per_sample;
    last_vol_db = volume_hundredth_db;
    if (bytes <= sizeof last_pcm) memcpy(last_pcm, pcm, bytes);
}

void recomp_audio_output_reset_voice(uint32_t slot)
{
    ++reset_count;
    last_slot = slot;
}

/* Synthetic capture stub. */
static bool capture_enabled = true;
static bool capture_opened;
static bool capture_muted;
static uint8_t capture_fill = 0x5au;

bool recomp_voice_capture_enabled(void) { return capture_enabled; }
bool recomp_voice_capture_open(uint32_t r, uint32_t c, uint32_t b)
{
    (void)r; (void)c; (void)b;
    capture_opened = true;
    return true;
}
void recomp_voice_capture_close(void) { capture_opened = false; }
uint32_t recomp_voice_capture_read(uint8_t *out, uint32_t bytes)
{
    if (capture_muted) { memset(out, 0, bytes); return 0u; }
    memset(out, capture_fill, bytes);
    return bytes;
}
void recomp_voice_capture_trim(void) {}
void recomp_voice_capture_set_muted(bool muted) { capture_muted = muted; }
bool recomp_voice_capture_muted(void) { return capture_muted; }
void recomp_voice_capture_set_source(RecompVoiceCaptureSource source) { (void)source; }

/* The lifted functions the VOICE OUTPUT bindings wrap. */
static unsigned build_calls, apply_calls;
static uint32_t applied_value;
void sub_00079A90(void)
{
    ++build_calls;
    recomp_runtime.registers.esp += 4u;
}
void sub_002A6A50(void)
{
    ++apply_calls;
    applied_value = *recomp_memory_u32(recomp_runtime.registers.esp + 4u);
    recomp_runtime.registers.esp += 4u;
}
/* menu_wrap_index as its disassembly (0x2ac340) runs it. */
void sub_002AC340(void)
{
    const uint32_t esp = recomp_runtime.registers.esp;
    uint8_t *value = recomp_memory(*recomp_memory_u32(esp + 4u), 1u);
    const int32_t dir = (int32_t)*recomp_memory_u32(esp + 8u);
    uint8_t lo = *recomp_memory(esp + 12u, 1u), hi = *recomp_memory(esp + 16u, 1u);
    if (lo > hi) {
        const uint8_t t = lo;
        lo = hi;
        hi = t;
    }
    recomp_runtime.registers.esp += 4u;
    if (dir > 0 && *value >= hi) *value = lo;
    else if (dir < 0 && *value <= lo) *value = hi;
    else {
        if (dir > 0) ++*value;
        if (dir < 0) --*value;
        if (*value > hi) *value = hi;
        else if (*value < lo) *value = lo;
    }
}

static void call_cdecl(RecompFunction fn, const uint32_t *args, unsigned count)
{
    const uint32_t base_esp = 0x10000u;
    recomp_runtime.registers.esp = base_esp;
    *recomp_memory_u32(base_esp) = 0x00123456u;
    for (unsigned i = 0u; i < count; ++i) *recomp_memory_u32(base_esp + 4u + i * 4u) = args[i];
    fn();
    check("cdecl return pops only the return address", recomp_runtime.registers.esp == base_esp + 4u);
}

static uint8_t step_voice_choice(uint32_t address, int32_t dir, uint32_t hi)
{
    const uint32_t args[4] = {address, (uint32_t)dir, 0u, hi};
    call_cdecl(recomp_xvoice_lookup_manual(0x002ac340u), args, 4u);
    return ram[address];
}

static uint32_t call_fn(RecompFunction fn, const uint32_t *args, unsigned count)
{
    const uint32_t base_esp = 0x10000u;
    recomp_runtime.registers.esp = base_esp;
    *recomp_memory_u32(base_esp) = 0x00123456u;
    for (unsigned i = 0u; i < count; ++i) *recomp_memory_u32(base_esp + 4u + i * 4u) = args[i];
    fn();
    check("stdcall stack cleaned", recomp_runtime.registers.esp == base_esp + 4u + count * 4u);
    return recomp_runtime.registers.eax;
}

static uint32_t reenter_stream_obj;
static void release_stream_in_callback(void)
{
    const uint32_t args[1] = {reenter_stream_obj};
    const uint32_t saved_esp = recomp_runtime.registers.esp;
    const uint32_t nested_esp = 0x12000u;
    recomp_runtime.registers.esp = nested_esp;
    *recomp_memory_u32(nested_esp) = 0x00123456u;
    *recomp_memory_u32(nested_esp + 4u) = args[0];
    recomp_dsound_stream_lookup_manual(0x00363fb7u)();
    recomp_runtime.registers.esp = saved_esp;
}

int main(void)
{
    recomp_input_adapter_reset();
    recomp_input_adapter_set_voice_mask(1u);
    recomp_xvoice_reset();
    recomp_dsound_streams_reset();

    /* 1. Virtual Xbox Communicator via XPeekDevices / XGetDevices / XGetDeviceChanges. */
    const uint32_t peek_args[3] = {0x003b8594u, 0x30000u, 0x30004u};
    check("XPeekDevices reports mic on port 0",
        call_fn(recomp_input_lookup_manual(0x003b98d2u), peek_args, 3u) == 1u);
    const uint32_t hp_peek[3] = {0x003b85a0u, 0u, 0u};
    check("XPeekDevices reports headphone on port 0",
        call_fn(recomp_input_lookup_manual(0x003b98d2u), hp_peek, 3u) == 1u);
    const uint32_t chg_args[3] = {0x003b8594u, 0x30008u, 0x3000cu};
    check("XGetDeviceChanges reports initial mic insertion",
        call_fn(recomp_input_lookup_manual(0x003b9935u), chg_args, 3u) == 1u &&
        *recomp_memory_u32(0x30008u) == 1u && *recomp_memory_u32(0x3000cu) == 0u);

    /* 2. XVoiceCreateMediaObjectEx mic capture & callback cadence. */
    const uint32_t wfx16 = 0x31000u;
    *recomp_memory_u16(wfx16 + 0u) = 1u;
    *recomp_memory_u16(wfx16 + 2u) = 1u;
    *recomp_memory_u32(wfx16 + 4u) = 16000u;
    *recomp_memory_u16(wfx16 + 14u) = 16u;
    const uint32_t mic_out = 0x31020u;
    const uint32_t xvoice_args[7] = {0x003b8594u, 0u, 2u, wfx16, 0x002c2a22u, 0xdeadbeefu, mic_out};
    /* RECOMP_VOICE=0 opt-out refuses XVoice creation without opening capture. */
    capture_enabled = false;
    check("XVoiceCreateMediaObjectEx fails when capture disabled",
        call_fn(recomp_xvoice_lookup_manual(0x003c123eu), xvoice_args, 7u) == 0x8007048fu && !capture_opened);
    capture_enabled = true;

    check("XVoiceCreateMediaObjectEx mic succeeds",
        call_fn(recomp_xvoice_lookup_manual(0x003c123eu), xvoice_args, 7u) == 0u);
    const uint32_t mic_obj = *recomp_memory_u32(mic_out);
    check("mic object has real vtable and opened capture",
        mic_obj != 0u && *recomp_memory_u32(mic_obj) == 0x0046c30cu && capture_opened);

    const uint32_t xmp = 0x31100u, pcm_buf = 0x32000u, comp_addr = 0x31120u, stat_addr = 0x31124u;
    *recomp_memory_u32(xmp + 0x00u) = pcm_buf;
    *recomp_memory_u32(xmp + 0x04u) = 0x280u;
    *recomp_memory_u32(xmp + 0x08u) = comp_addr;
    *recomp_memory_u32(xmp + 0x0cu) = stat_addr;
    *recomp_memory_u32(xmp + 0x10u) = 7u;
    const uint32_t proc_args[3] = {mic_obj, 0u, xmp};
    check("mic Process queues packet",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u &&
        *recomp_memory_u32(stat_addr) == 1u);

    /* Enqueue respects dwMaxAttachedPackets (2), and hidden rollback does not duplicate. */
    rollback_hidden = true;
    check("hidden rollback Process does not occupy a second host slot",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u);
    rollback_hidden = false;
    check("second live packet fills max_packets=2",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u);
    check("third live packet rejected at max_packets=2",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0x80004005u);
    *recomp_memory_u32(stat_addr) = 0u;
    rollback_hidden = true;
    check("hidden rollback Process still succeeds and sets PENDING when buffer is queued",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u &&
        *recomp_memory_u32(stat_addr) == 1u);
    *recomp_memory_u32(xmp + 0x00u) = pcm_buf + 0x400u; /* unseen buffer while queue is full */
    check("hidden rollback Process rejects unseen buffer when host queue is full",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0x80004005u);
    *recomp_memory_u32(xmp + 0x00u) = pcm_buf;
    rollback_hidden = false;
    /* Drain the extra queued packet with flush so the cadence test starts clean. */
    {
        const uint32_t flush_mic[1] = {mic_obj};
        rollback_hidden = true;
        check("hidden rollback flush skips callbacks",
            call_fn(recomp_xvoice_lookup_manual(0x003c06f1u), flush_mic, 1u) == 0u && cb_count == 0u);
        rollback_hidden = false;
        check("live flush drains both queued packets",
            call_fn(recomp_xvoice_lookup_manual(0x003c06f1u), flush_mic, 1u) == 0u && cb_count == 2u);
        cb_count = 0u;
    }
    /* Hidden replay of an already-flushed buffer reapplies its recorded FLUSHED status;
       an unseen buffer on an open queue is enqueued and completes once live. */
    *recomp_memory_u32(comp_addr) = 99u;
    *recomp_memory_u32(stat_addr) = 1u;
    rollback_hidden = true;
    check("hidden rollback replay of flushed buffer reapplies FLUSHED",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u &&
        *recomp_memory_u32(stat_addr) == 3u && *recomp_memory_u32(comp_addr) == 0u);
    *recomp_memory_u32(xmp + 0x00u) = pcm_buf + 0x400u; /* unseen buffer on empty queue */
    *recomp_memory_u32(stat_addr) = 0u;
    check("hidden rollback unseen buffer enqueues as PENDING",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u &&
        *recomp_memory_u32(stat_addr) == 1u);
    rollback_hidden = false;
    recomp_xvoice_pump(800u);
    recomp_xvoice_pump(820u);
    check("unseen hidden-queued buffer completes once live",
        cb_count == 1u && *recomp_memory_u32(stat_addr) == 0u);
    cb_count = 0u;
    *recomp_memory_u32(xmp + 0x00u) = pcm_buf;
    check("requeue single mic packet for cadence test",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u);

    /* Pump arms timer at t=1000; hidden rollback frame must not pump; t=1020 completes! */
    recomp_xvoice_pump(1000u);
    check("no immediate completion", cb_count == 0u);
    rollback_hidden = true;
    recomp_xvoice_pump(1050u);
    check("hidden rollback rerun does not pump mic", cb_count == 0u);
    rollback_hidden = false;
    recomp_xvoice_pump(1020u);
    check("mic packet completed at 20 ms with captured PCM and callback",
        cb_count == 1u && cb_log[0].address == 0x002c2a22u && cb_log[0].arg0 == 0xdeadbeefu &&
        cb_log[0].arg1 == 7u && cb_log[0].arg2 == 0u &&
        *recomp_memory_u32(comp_addr) == 0x280u && *recomp_memory_u32(stat_addr) == 0u &&
        ram[pcm_buf] == 0x5au && ram[pcm_buf + 0x27fu] == 0x5au);

    /* Idle gap must reset pacing so resuming after silence still waits 20 ms. */
    check("requeue mic packet after idle",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), proc_args, 3u) == 0u);
    recomp_xvoice_pump(5000u);
    check("idle resume arms timer instead of completing immediately", cb_count == 1u);
    recomp_xvoice_pump(5020u);
    check("idle resume completes after 20 ms", cb_count == 2u);

    /* F7 mute key toggles on rising edge only and stays suppressed while typing chat. */
    recomp_xvoice_poll_mute_key(true, true);
    check("mute key ignored while typing", !capture_muted);
    recomp_xvoice_poll_mute_key(false, false);
    recomp_xvoice_poll_mute_key(true, false);
    recomp_xvoice_poll_mute_key(true, false);
    check("mute key toggles once on rising edge", capture_muted);
    recomp_xvoice_poll_mute_key(false, false);
    recomp_xvoice_poll_mute_key(true, false);
    check("mute key unmutes on next press", !capture_muted);

    const uint32_t rel_mic[1] = {mic_obj};
    check("mic Release closes capture",
        call_fn(recomp_xvoice_lookup_manual(0x003c13d7u), rel_mic, 1u) == 0u && !capture_opened);

    /* 2b. Headphone XMO submits PCM to dedicated voice output slot 272. */
    const uint32_t hp_out = 0x31024u;
    const uint32_t hp_args[7] = {0x003b85a0u, 0u, 2u, wfx16, 0x002c2a39u, 0x1234u, hp_out};
    check("XVoiceCreateMediaObjectEx headphone succeeds",
        call_fn(recomp_xvoice_lookup_manual(0x003c123eu), hp_args, 7u) == 0u);
    const uint32_t hp_obj = *recomp_memory_u32(hp_out);
    memset(ram + pcm_buf, 0x77, 0x280u);
    const uint32_t hp_proc[3] = {hp_obj, xmp, 0u};
    check("headphone Process plays PCM on slot 272",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), hp_proc, 3u) == 0u &&
        submit_count == 1u &&
        last_slot == RECOMP_AUDIO_OUTPUT_VOICE_SLOT_BASE + RECOMP_AUDIO_OUTPUT_VOICE_STREAM_SLOTS &&
        last_bytes == 0x280u && last_rate == 16000u && last_pcm[0] == 0x77u);
    preview_active = true;
    check("headphone Process stays quiet during the Opus voice preview",
        call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), hp_proc, 3u) == 0u && submit_count == 1u);
    preview_active = false;
    const uint32_t rel_hp[1] = {hp_obj};
    check("headphone Release resets slot",
        call_fn(recomp_xvoice_lookup_manual(0x003c13d7u), rel_hp, 1u) == 0u);
    submit_count = 0u;
    reset_count = 0u;

    /* 3. DirectSoundCreateStream + MixBins + Process -> audio_output + FlushEx. */
    const uint32_t wfx8 = 0x33000u;
    *recomp_memory_u16(wfx8 + 0u) = 1u;
    *recomp_memory_u16(wfx8 + 2u) = 1u;
    *recomp_memory_u32(wfx8 + 4u) = 8000u;
    *recomp_memory_u16(wfx8 + 14u) = 16u;
    const uint32_t pairs = 0x33020u;
    *recomp_memory_u32(pairs + 0u) = 23u;
    *recomp_memory_u32(pairs + 4u) = (uint32_t)-10000; /* muted bin */
    *recomp_memory_u32(pairs + 8u) = 2u;
    *recomp_memory_u32(pairs + 12u) = (uint32_t)-300;  /* audible TV bin */
    const uint32_t mixbins = 0x33040u;
    *recomp_memory_u32(mixbins + 0u) = 2u;
    *recomp_memory_u32(mixbins + 4u) = pairs;
    const uint32_t desc = 0x33060u;
    *recomp_memory_u32(desc + 0x00u) = 0x40000000u;
    *recomp_memory_u32(desc + 0x04u) = 2u;
    *recomp_memory_u32(desc + 0x08u) = wfx8;
    *recomp_memory_u32(desc + 0x0cu) = 0x002c42a4u;
    *recomp_memory_u32(desc + 0x10u) = 0xcafebabeu;
    *recomp_memory_u32(desc + 0x14u) = mixbins;
    const uint32_t stream_out = 0x33090u;
    const uint32_t create_args[2] = {desc, stream_out};
    check("DirectSoundCreateStream succeeds",
        call_fn(recomp_dsound_stream_lookup_manual(0x00366257u), create_args, 2u) == 0u);
    const uint32_t stream = *recomp_memory_u32(stream_out);
    check("stream object has real vtable", stream != 0u && *recomp_memory_u32(stream) == 0x0046c1f8u);

    const uint32_t spcm = 0x34000u;
    memset(ram + spcm, 0x33, 0x140u);
    *recomp_memory_u32(xmp + 0x00u) = spcm;
    *recomp_memory_u32(xmp + 0x04u) = 0x140u;
    *recomp_memory_u32(xmp + 0x08u) = comp_addr;
    *recomp_memory_u32(xmp + 0x0cu) = stat_addr;
    *recomp_memory_u32(xmp + 0x10u) = 1u;
    const uint32_t sproc[3] = {stream, xmp, 0u};
    check("stream Process submits PCM to voice audio_output slot",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u &&
        submit_count == 1u && last_slot == RECOMP_AUDIO_OUTPUT_VOICE_SLOT_BASE &&
        last_bytes == 0x140u && last_rate == 8000u && last_ch == 1u && last_bits == 16u &&
        last_vol_db == -300 && last_pcm[0] == 0x33u);

    const uint32_t st_out = 0x330a0u;
    const uint32_t gst_args[2] = {stream, st_out};
    check("GetStatus reports READY | PLAYING",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364104u), gst_args, 2u) == 0u &&
        *recomp_memory_u32(st_out) == (0x1u | 0x10000u));
    rollback_hidden = true;
    check("GetStatus on a hidden rollback frame reports READY without PLAYING",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364104u), gst_args, 2u) == 0u &&
        *recomp_memory_u32(st_out) == 0x1u);
    rollback_hidden = false;

    /* SetHeadroom takes hundredths of a dB (600 = -6 dB), matching dsound_buffer_adapter.c. */
    const uint32_t hr_args[2] = {stream, 600u};
    check("SetHeadroom(600) drops volume by 600 hundredth-dB",
        call_fn(recomp_dsound_stream_lookup_manual(0x0036490au), hr_args, 2u) == 0u &&
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u &&
        submit_count == 2u && last_vol_db == -900);
    /* Flush those 2 queued packets before testing mute (max_packets=2). */
    cb_count = 0u;
    const uint32_t fl_args[4] = {stream, 0u, 0u, 1u};
    check("FlushEx drains headroom test packets",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u && cb_count == 2u);
    preview_active = true;
    check("stream Process stays quiet during the Opus voice preview",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u && submit_count == 2u);
    preview_active = false;
    check("FlushEx drains the preview packet",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u);

    /* Muting all mixbins silences subsequent packets. */
    *recomp_memory_u32(pairs + 12u) = (uint32_t)-10000;
    const uint32_t mv_args[2] = {stream, mixbins};
    check("SetMixBinVolumes updates mute",
        call_fn(recomp_dsound_stream_lookup_manual(0x0036490fu), mv_args, 2u) == 0u);
    check("muted packet does not submit audio",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u && submit_count == 2u);

    /* FlushEx immediately drains queued packets and clears PLAYING bit. */
    cb_count = 0u;
    check("FlushEx succeeds and flushes queued packet",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u &&
        cb_count == 1u && cb_log[0].arg2 == 3u && reset_count >= 1u);
    check("GetStatus clears PLAYING after FlushEx",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364104u), gst_args, 2u) == 0u &&
        (*recomp_memory_u32(st_out) & 0x10000u) == 0u);

    /* Hidden FlushEx defers audio reset until resume, unless a later hidden Process cancels it. */
    const unsigned resets_before = reset_count;
    rollback_hidden = true;
    check("hidden FlushEx followed by hidden Process cancels deferred reset",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u &&
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u);
    rollback_hidden = false;
    recomp_dsound_streams_pump(5900u);
    check("cancelled deferred FlushEx does not wipe post-flush audio", reset_count == resets_before);
    rollback_hidden = true;
    check("hidden FlushEx defers audio reset",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u &&
        reset_count == resets_before);
    rollback_hidden = false;
    recomp_dsound_streams_pump(6000u);
    check("deferred FlushEx audio reset applies on resume", reset_count == resets_before + 1u);

    /* Re-entrant Release() inside a FlushEx callback must flush remaining packets safely. */
    cb_count = 0u;
    check("queue two packets for re-entrant flush",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u &&
        call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), sproc, 3u) == 0u);
    reenter_stream_obj = stream;
    cb_reenter = release_stream_in_callback;
    check("re-entrant Release inside FlushEx completes both packets safely",
        call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), fl_args, 4u) == 0u && cb_count == 2u);
    const uint32_t rel_stream[1] = {stream};
    check("already-released stream returns 0 on second Release",
        call_fn(recomp_dsound_stream_lookup_manual(0x00363fb7u), rel_stream, 1u) == 0u);

    /* Without an override the communicator follows Voice Chat each call: Off hides it. */
    recomp_input_adapter_reset();
    capture_enabled = false;
    check("Voice Chat Off hides the communicator", recomp_input_adapter_voice_mask() == 0u &&
        call_fn(recomp_input_lookup_manual(0x003b98d2u), peek_args, 3u) == 0u);
    check("Voice Chat Off refuses the mic", call_fn(recomp_xvoice_lookup_manual(0x003c123eu), xvoice_args, 7u) ==
        0x8007048fu);
    capture_enabled = true;
    check("Voice Chat Muted or On shows it again", recomp_input_adapter_voice_mask() == 1u &&
        call_fn(recomp_input_lookup_manual(0x003b98d2u), peek_args, 3u) == 1u);

    /* 4. VOICE OUTPUT OFF: the choice list gains OFF on the page build, once per boot. */
    {
        enum { LIST = 0x00679860u, PROFILE = 0x007fa4d5u };
        static const uint8_t retail[0x48] = {
            [0x00] = 2u, [0x01] = 0x28u, [0x02] = 1u, [0x05] = 1u, [0x1e] = 1u,
            [0x38] = 0x88u, [0x39] = 0x8du, [0x3a] = 0x67u,
            [0x3c] = 0x64u, [0x3d] = 0x40u, [0x3e] = 0x41u,
            [0x40] = 0x64u, [0x41] = 0x40u, [0x42] = 0x41u,
        };
        memcpy(ram + LIST, retail, sizeof retail);
        call_cdecl(recomp_xvoice_lookup_manual(0x00079a90u), NULL, 0u);
        const uint32_t text = *recomp_memory_u32(LIST + 0x3cu);
        check("the page build still runs the game's", build_calls == 1u);
        check("VOICE OUTPUT lists three choices", ram[LIST] == 3u && ram[LIST + 1u] == 0x28u && ram[LIST + 2u] == 1u);
        check("values map to slots 0, 1, 2 and back", ram[LIST + 4u] == 0u && ram[LIST + 5u] == 1u &&
            ram[LIST + 6u] == 2u && ram[LIST + 0x1du] == 0u && ram[LIST + 0x1eu] == 1u && ram[LIST + 0x1fu] == 2u);
        check("both text arrays read XBOX COMMUNICATOR, SPEAKER, OFF", text != 0x00414064u &&
            *recomp_memory_u32(LIST + 0x40u) == text && *recomp_memory_u32(text) == 0x27bu &&
            *recomp_memory_u32(text + 4u) == 0x27cu && *recomp_memory_u32(text + 8u) == 0x269u);
        check("the rest of the list is kept", *recomp_memory_u32(LIST + 0x38u) == 0x00678d88u &&
            *recomp_memory_u32(LIST + 0x44u) == 0u && memcmp(ram + LIST + 7u, retail + 7u, 0x1du - 7u) == 0);
        const uint32_t cursor = pool_cursor;
        call_cdecl(recomp_xvoice_lookup_manual(0x00079a90u), NULL, 0u);
        check("a second build changes nothing", build_calls == 2u && pool_cursor == cursor &&
            *recomp_memory_u32(LIST + 0x3cu) == text && ram[LIST] == 3u);

        /* The row steps COMMUNICATOR -> SPEAKER -> OFF and wraps both ways; other rows keep theirs. */
        ram[PROFILE] = 0u;
        check("right steps 0, 1, 2 and wraps to 0", step_voice_choice(PROFILE, 1, 1u) == 1u &&
            step_voice_choice(PROFILE, 1, 1u) == 2u && step_voice_choice(PROFILE, 1, 1u) == 0u);
        check("left wraps 0 to 2, then 1", step_voice_choice(PROFILE, -1, 1u) == 2u &&
            step_voice_choice(PROFILE, -1, 1u) == 1u);
        ram[PROFILE - 1u] = 9u;
        check("VOICE MASKING keeps 0..9", step_voice_choice(PROFILE - 1u, 1, 9u) == 0u &&
            step_voice_choice(PROFILE - 1u, -1, 9u) == 9u);
        ram[0x40000u] = 1u;
        check("another 0..1 row still wraps at 1", step_voice_choice(0x40000u, 1, 1u) == 0u &&
            step_voice_choice(0x40000u, 1, 1u) == 1u);

        /* Applying the profile value on main-menu enter also patches the list before voice_settings_build. */
        memcpy(ram + LIST, retail, sizeof retail);
        const uint32_t before_apply = pool_cursor;
        const uint32_t values[3][2] = {{0u, 0u}, {1u, 1u}, {2u, 1u}};
        for (unsigned i = 0u; i < 3u; ++i) {
            call_cdecl(recomp_xvoice_lookup_manual(0x002a6a50u), values[i], 1u);
            check("voicemail_set_speaker passes 0 and 1 and turns OFF into SPEAKER",
                apply_calls == i + 1u && applied_value == values[i][1]);
        }
        check("voicemail_set_speaker patches VOICE OUTPUT choices once before page build",
            ram[LIST] == 3u && *recomp_memory_u32(LIST + 0x3cu) != 0x00414064u &&
            pool_cursor == before_apply + 12u);

        /* OFF silences the headphone, the microphone and DirectSoundStream, and comes back live. */
        ram[PROFILE] = 0u;
        check("voice is on with COMMUNICATOR", !recomp_voice_output_off());
        ram[PROFILE] = 2u;
        check("VOICE OUTPUT OFF turns voice off", recomp_voice_output_off());
        ram[PROFILE] = 1u;
        capture_enabled = false;
        check("Voice Chat Off turns voice off", recomp_voice_output_off());
        capture_enabled = true;
        ram[PROFILE] = 0u;

        recomp_xvoice_reset();
        submit_count = 0u;
        check("a mic XMO opens the microphone",
            call_fn(recomp_xvoice_lookup_manual(0x003c123eu), xvoice_args, 7u) == 0u && capture_opened);
        const uint32_t mic = *recomp_memory_u32(mic_out);
        check("a headphone XMO opens",
            call_fn(recomp_xvoice_lookup_manual(0x003c123eu), hp_args, 7u) == 0u);
        const uint32_t hp = *recomp_memory_u32(hp_out);
        ram[PROFILE] = 2u;
        recomp_xvoice_pump(9000u);
        check("OFF closes the microphone but keeps the communicator",
            !capture_opened && recomp_input_adapter_voice_mask() == 1u);
        *recomp_memory_u32(xmp + 0x00u) = pcm_buf;
        *recomp_memory_u32(xmp + 0x04u) = 0x280u;
        memset(ram + pcm_buf, 0x11, 0x280u);
        const uint32_t mic_proc[3] = {mic, 0u, xmp};
        cb_count = 0u;
        check("OFF still takes mic packets", call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), mic_proc, 3u) == 0u);
        recomp_xvoice_pump(9020u);
        recomp_xvoice_pump(9040u);
        check("OFF fills mic packets with silence", cb_count == 1u && ram[pcm_buf] == 0u &&
            ram[pcm_buf + 0x27fu] == 0u);
        const uint32_t hp_packet[3] = {hp, xmp, 0u};
        check("OFF keeps the headphone quiet",
            call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), hp_packet, 3u) == 0u && submit_count == 0u);
        const uint32_t flush_hp[1] = {hp};
        (void)call_fn(recomp_xvoice_lookup_manual(0x003c06f1u), flush_hp, 1u);
        ram[PROFILE] = 1u;
        recomp_xvoice_pump(9060u);
        check("back on, the microphone reopens", capture_opened);
        check("back on, the headphone plays",
            call_fn(recomp_xvoice_lookup_manual(0x003c0f72u), hp_packet, 3u) == 0u && submit_count == 1u);
        (void)call_fn(recomp_xvoice_lookup_manual(0x003c06f1u), flush_hp, 1u);

        *recomp_memory_u32(pairs + 12u) = (uint32_t)-300;
        check("a voice stream opens",
            call_fn(recomp_dsound_stream_lookup_manual(0x00366257u), create_args, 2u) == 0u);
        const uint32_t voice_stream = *recomp_memory_u32(stream_out);
        *recomp_memory_u32(xmp + 0x00u) = spcm;
        *recomp_memory_u32(xmp + 0x04u) = 0x140u;
        const uint32_t vproc[3] = {voice_stream, xmp, 0u};
        const uint32_t vflush[4] = {voice_stream, 0u, 0u, 1u};
        submit_count = 0u;
        ram[PROFILE] = 2u;
        check("OFF keeps DirectSoundStream voice quiet",
            call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), vproc, 3u) == 0u && submit_count == 0u);
        (void)call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), vflush, 4u);
        ram[PROFILE] = 0u;
        capture_enabled = false;
        check("Voice Chat Off keeps incoming voice quiet too",
            call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), vproc, 3u) == 0u && submit_count == 0u);
        (void)call_fn(recomp_dsound_stream_lookup_manual(0x00364914u), vflush, 4u);
        capture_enabled = true;
        check("Voice Chat back on plays it",
            call_fn(recomp_dsound_stream_lookup_manual(0x00364155u), vproc, 3u) == 0u && submit_count == 1u);
        recomp_xvoice_reset();
        recomp_dsound_streams_reset();
    }

    if (failures != 0) return 1;
    puts("PASS voice adapter covers virtual communicator, XVoice mic XMO, DirectSoundStream playback "
         "and VOICE OUTPUT OFF");
    return 0;
}
