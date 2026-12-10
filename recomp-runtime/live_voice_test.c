/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The host Opus voice engine (live_voice.c) against a scripted guest voice
   state, transport and microphone. With "xhv" (RECOMP_VOICE_CODEC=xhv) it
   checks that the engine stays out of the way. */
#include "audio_output.h"
#include "live_voice.h"
#include "runtime.h"
#include "voice_capture.h"
#include "xvoice_adapter.h"

#include <opus.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;

static int failures;

static void check(const char *name, bool ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL live_voice: %s\n", name);
        ++failures;
    }
}

/* --- guest memory: 16 MB covers every voice address --- */
static uint8_t ram[0x01000000u];

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    if (address > sizeof ram || width > sizeof ram - address) abort();
    return ram + address;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, 4u);
}

static void put32(uint32_t address, uint32_t value) { memcpy(ram + address, &value, 4u); }
static void put64(uint32_t address, uint64_t value) { memcpy(ram + address, &value, 8u); }
static void put_mask(float spec, float pitch, float whisper, float robot)
{
    const float mask[4] = {spec, pitch, whisper, robot};
    memcpy(ram + 0x00f24b44u, mask, sizeof mask);
}

static bool hidden;
static bool session;
bool recomp_live_rollback_hidden(void) { return hidden; }
bool recomp_live_rollback_active(void) { return session; }
void recomp_dsound_output_lock(void) {}
void recomp_dsound_output_unlock(void) {}

/* --- audio output: what each host voice slot was given --- */
enum { SLOTS = RECOMP_AUDIO_OUTPUT_SLOTS, FRAME = 960 };
static unsigned submits[SLOTS], resets[SLOTS];
static int16_t played[SLOTS][64][FRAME];
static bool format_ok = true;

void recomp_audio_output_submit(uint32_t slot, const uint8_t *pcm, uint32_t bytes, uint32_t sample_rate,
    uint32_t channels, uint32_t bits_per_sample, int32_t volume_hundredth_db)
{
    if (slot >= SLOTS) abort();
    format_ok = format_ok && bytes == FRAME * 2u && sample_rate == 48000u && channels == 1u &&
        bits_per_sample == 16u && volume_hundredth_db == 0;
    memcpy(played[slot][submits[slot] % 64u], pcm, FRAME * 2u);
    ++submits[slot];
}

void recomp_audio_output_reset_voice(uint32_t slot)
{
    if (slot >= SLOTS) abort();
    ++resets[slot];
}

static void clear_output(void)
{
    memset(submits, 0, sizeof submits);
    memset(resets, 0, sizeof resets);
}

/* --- microphone: a 300 Hz tone, one 20 ms frame per frames_ready --- */
static bool capture_open;
static unsigned frames_ready, frames_read;
static double tone_phase;
static const double TONE_AMPLITUDE = 6000.0;

/* Voice Chat Off or VOICE OUTPUT OFF (xvoice_adapter.c). */
static bool voice_off;
bool recomp_voice_output_off(void) { return voice_off; }
bool recomp_voice_capture_host_open(void) { return capture_open = true; }
void recomp_voice_capture_host_close(void) { capture_open = false; }
uint32_t recomp_voice_capture_host_read(int16_t *out, uint32_t samples)
{
    if (!capture_open || frames_ready == 0u || samples != FRAME) return 0u;
    --frames_ready;
    ++frames_read;
    for (uint32_t i = 0u; i < samples; ++i) {
        out[i] = (int16_t)lrint(TONE_AMPLITUDE * sin(tone_phase));
        tone_phase += 6.283185307179586 * 300.0 / 48000.0;
    }
    return samples;
}

/* --- transport: sends are recorded, receives come from the inbox --- */
typedef struct Packet {
    uint32_t ina;
    int size;
    uint8_t data[512];
} Packet;
static bool transport_opus, peer_b_opus = true;
static Packet sent[256], inbox[64];
static unsigned sent_count, inbox_head, inbox_count;

static uint32_t ina_of(uint8_t last)
{
    const uint8_t bytes[4] = {10u, 0u, 0u, last};
    uint32_t ina;
    memcpy(&ina, bytes, 4u);
    return ina;
}

void recomp_live_transport_set_voice_opus(bool enabled) { transport_opus = enabled; }
bool recomp_live_transport_peer_opus(uint32_t ina) { return transport_opus && peer_b_opus && ina == ina_of(2u); }
bool recomp_live_transport_voice_send(uint32_t ina, const uint8_t *data, size_t size)
{
    if (sent_count < 256u && size <= 512u) {
        sent[sent_count].ina = ina;
        sent[sent_count].size = (int)size;
        memcpy(sent[sent_count].data, data, size);
        ++sent_count;
    }
    return true;
}
int recomp_live_transport_voice_receive(uint32_t *ina, uint8_t *data, size_t capacity)
{
    if (inbox_head == inbox_count) return -1;
    const Packet *packet = &inbox[inbox_head++ % 64u];
    const size_t size = (size_t)packet->size < capacity ? (size_t)packet->size : capacity;
    memcpy(data, packet->data, size);
    *ina = packet->ina;
    return (int)size;
}

static void deliver(uint32_t ina, uint16_t seq, const uint8_t *opus, int size)
{
    Packet *packet = &inbox[inbox_count++ % 64u];
    packet->ina = ina;
    packet->size = 3 + size;
    packet->data[0] = 1u;
    packet->data[1] = (uint8_t)(seq >> 8);
    packet->data[2] = (uint8_t)seq;
    memcpy(packet->data + 3, opus, (size_t)size);
}

/* --- the guest's voice state --- */
enum {
    REMOTE_TALKER = 0x00f24bf8u,
    LOCAL_TALKER = 0x00f24b78u,
    USERS = 0x00800000u,
    MEMBER_LOCAL = 0x00800100u,
    MEMBER_REMOTE = 0x00800200u,
    XUID_LOCAL = 0x1111u,
    XUID_REMOTE = 0x2222u,
    PEER_SLOT = RECOMP_AUDIO_OUTPUT_HOST_VOICE_SLOT_BASE + 1,
    PREVIEW_SLOT = RECOMP_AUDIO_OUTPUT_HOST_VOICE_SLOT_BASE,
};

static void setup_guest(void)
{
    memset(ram, 0, sizeof ram);
    put32(0x00f24ae8u, 0x00900000u); /* the XHV engine */
    put32(0x00f24b60u, 0u);          /* port 0 talks */
    put32(LOCAL_TALKER + 0x04u, 1u); /* voice on */
    put32(REMOTE_TALKER + 0x00u, 1u);
    put32(REMOTE_TALKER + 0x04u, 0u);
    put64(REMOTE_TALKER + 0x08u, XUID_REMOTE);
    put32(0x00f1d2e8u, USERS); /* signed in, voice allowed */
    put32(0x00f1cb0cu, 0u);
    put32(0x00f099ecu, 2u);
    put32(0x00f192a8u, MEMBER_LOCAL);
    put32(0x00f192acu, MEMBER_REMOTE);
    put64(MEMBER_LOCAL, XUID_LOCAL);
    put32(MEMBER_LOCAL + 0x18u, ina_of(1u));
    put64(MEMBER_REMOTE, XUID_REMOTE);
    put32(MEMBER_REMOTE + 0x18u, ina_of(2u));
    put_mask(-1.0f, -1.0f, -1.0f, -1.0f);
}

static double frame_rms(const int16_t *pcm)
{
    double sum = 0.0;
    for (unsigned i = 0u; i < FRAME; ++i) sum += (double)pcm[i] * pcm[i];
    return sqrt(sum / FRAME);
}

/* Power at one frequency (Goertzel), per sample. */
static double tone_power(const int16_t *pcm, double hz)
{
    const double k = 2.0 * cos(6.283185307179586 * hz / 48000.0);
    double s1 = 0.0, s2 = 0.0;
    for (unsigned i = 0u; i < FRAME; ++i) {
        const double s0 = pcm[i] + k * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return (s1 * s1 + s2 * s2 - k * s1 * s2) / FRAME;
}

static uint64_t now = 1000u;

static void pump_frames(unsigned frames)
{
    for (unsigned i = 0u; i < frames; ++i) {
        now += 20u;
        recomp_live_voice_pump(now);
    }
}

static void check_xhv(void)
{
    setup_guest();
    frames_ready = 5u;
    pump_frames(5u);
    uint32_t talking = 7u;
    check("xhv: no microphone stream", !capture_open && frames_read == 0u);
    check("xhv: nothing sent and Opus not offered", sent_count == 0u && !transport_opus);
    check("xhv: the game answers voice_is_talking", !recomp_live_voice_talking(XUID_REMOTE, &talking) && talking == 7u);
    put32(0x00f24b00u, 1u);
    put32(0x00f24cbcu, 1u);
    pump_frames(1u);
    check("xhv: no preview takes over the game's", !recomp_live_voice_preview_active());
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "xhv") == 0) {
        check_xhv();
        if (failures == 0) printf("live_voice (xhv): all tests passed\n");
        return failures == 0 ? 0 : 1;
    }

    setup_guest();
    /* --- off from the first pump: nothing latches --- */
    voice_off = true;
    frames_ready = 2u;
    deliver(ina_of(2u), 50u, (const uint8_t *)"", 4);
    pump_frames(3u);
    check("off from the start: Opus is still offered", transport_opus);
    check("off from the start: no microphone, nothing sent", !capture_open && sent_count == 0u && frames_ready == 2u);
    check("off from the start: arriving frames are dropped unheard", inbox_head == inbox_count &&
        submits[PEER_SLOT] == 0u);
    voice_off = false;
    frames_ready = 0u;

    /* --- sending --- */
    frames_ready = 6u;
    pump_frames(3u);
    check("the engine offers Opus to the transport", transport_opus);
    check("the microphone opens while the XHV engine runs", capture_open);
    check("every captured frame is read", frames_read == 6u);
    bool seq_ok = sent_count == 6u;
    for (unsigned i = 0u; i < sent_count; ++i)
        seq_ok = seq_ok && sent[i].ina == ina_of(2u) && sent[i].data[0] == 1u &&
            (sent[i].data[1] << 8 | sent[i].data[2]) == (int)(i + 1u) && sent[i].size > 10;
    check("each frame goes to the Opus peer as [1][seq][opus]", seq_ok);

    /* --- round trip: the sent frames come back as the other player's, one a frame --- */
    const unsigned round_trip = sent_count;
    for (unsigned i = 0u; i < round_trip; ++i) {
        const uint16_t seq = (uint16_t)(sent[i].data[1] << 8 | sent[i].data[2]);
        deliver(ina_of(2u), seq, sent[i].data + 3, sent[i].size - 3);
        pump_frames(1u);
    }
    check("playback waits for 40 ms of frames", submits[PEER_SLOT] == round_trip - 1u);
    pump_frames(1u);
    check("the frames play on the talker's host voice slot", submits[PEER_SLOT] == round_trip && format_ok);
    const int16_t *last = played[PEER_SLOT][4];
    const double gain = frame_rms(last) / (TONE_AMPLITUDE / sqrt(2.0));
    /* RECOMP_VOICE_VOLUME=50 for this run (CMakeLists.txt). */
    check("Opus carries the 300 Hz tone at half volume", gain > 0.35 && gain < 0.65 &&
        tone_power(last, 300.0) > 20.0 * tone_power(last, 1200.0));
    uint32_t talking = 0u;
    check("voice_is_talking: the Opus talker is talking", recomp_live_voice_talking(XUID_REMOTE, &talking) &&
        talking == 1u);
    check("voice_is_talking: the local player is the game's", !recomp_live_voice_talking(0u, &talking));
    session = true;
    check("voice_is_talking: a rollback session keeps the game's", !recomp_live_voice_talking(XUID_REMOTE, &talking));
    session = false;
    pump_frames(15u);
    check("the end of the stream is concealed for 60 ms", submits[PEER_SLOT] == round_trip + 3u);
    check("voice_is_talking: quiet after 200 ms", recomp_live_voice_talking(XUID_REMOTE, &talking) && talking == 0u);
    check("a drained slot resets once", resets[PEER_SLOT] == 1u);
    peer_b_opus = false;
    check("voice_is_talking: a legacy peer is the game's", !recomp_live_voice_talking(XUID_REMOTE, &talking));
    peer_b_opus = true;

    /* --- jitter buffer: order, FEC/PLC, stop and restart --- */
    OpusEncoder *encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, NULL);
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(24000));
    int16_t loud[FRAME], quiet[FRAME];
    for (unsigned i = 0u; i < FRAME; ++i) {
        loud[i] = (int16_t)lrint(8000.0 * sin(6.283185307179586 * 300.0 * i / 48000.0));
        quiet[i] = 0;
    }
    uint8_t loud_opus[400], quiet_opus[400];
    int loud_size = opus_encode(encoder, loud, FRAME, loud_opus, sizeof loud_opus);
    opus_encoder_ctl(encoder, OPUS_RESET_STATE);
    const int quiet_size = opus_encode(encoder, quiet, FRAME, quiet_opus, sizeof quiet_opus);
    opus_encoder_ctl(encoder, OPUS_RESET_STATE);
    loud_size = opus_encode(encoder, loud, FRAME, loud_opus, sizeof loud_opus);
    clear_output();
    deliver(ina_of(2u), 101u, quiet_opus, quiet_size); /* arrives first */
    deliver(ina_of(2u), 100u, loud_opus, loud_size);
    pump_frames(1u);
    check("two frames start playback in sequence order", submits[PEER_SLOT] == 1u &&
        frame_rms(played[PEER_SLOT][0]) > 1000.0);
    pump_frames(1u);
    check("the later frame follows", submits[PEER_SLOT] == 2u &&
        frame_rms(played[PEER_SLOT][1]) < frame_rms(played[PEER_SLOT][0]));
    deliver(ina_of(2u), 102u, loud_opus, loud_size);
    deliver(ina_of(2u), 104u, loud_opus, loud_size); /* 103 is lost */
    pump_frames(3u);
    check("a lost frame is concealed in place", submits[PEER_SLOT] == 5u);
    pump_frames(6u);
    check("concealment stops after 60 ms", submits[PEER_SLOT] == 8u);
    deliver(ina_of(2u), 90u, loud_opus, loud_size);
    pump_frames(1u);
    check("an old frame after a stop starts nothing on its own at once", submits[PEER_SLOT] == 8u);
    pump_frames(4u);
    check("a lone frame plays after 60 ms", submits[PEER_SLOT] >= 9u);
    pump_frames(20u);

    /* --- mute and unregister --- */
    clear_output();
    sent_count = 0u;
    put32(REMOTE_TALKER + 0x04u, 1u); /* muted */
    deliver(ina_of(2u), 200u, loud_opus, loud_size);
    deliver(ina_of(2u), 201u, loud_opus, loud_size);
    frames_ready = 2u;
    pump_frames(4u);
    check("a muted talker is neither heard nor sent to", submits[PEER_SLOT] == 0u && sent_count == 0u);
    put32(REMOTE_TALKER + 0x04u, 0u);
    deliver(ina_of(2u), 202u, loud_opus, loud_size);
    deliver(ina_of(2u), 203u, loud_opus, loud_size);
    pump_frames(1u);
    check("unmuted, the talker plays again", submits[PEER_SLOT] == 1u);
    put32(REMOTE_TALKER + 0x00u, 0u); /* unregistered mid-word */
    pump_frames(1u);
    check("an unregistered talker stops at once and its slot resets", submits[PEER_SLOT] == 1u &&
        resets[PEER_SLOT] == 1u);
    put32(REMOTE_TALKER + 0x00u, 1u);

    /* --- the game's gates on sending --- */
    sent_count = 0u;
    put32(USERS + 0x08u, 0x00010000u); /* XONLINE_USER_VOICE_NOT_ALLOWED */
    frames_ready = 2u;
    pump_frames(2u);
    check("a user without voice privileges sends nothing", sent_count == 0u && frames_read > 0u);
    put32(USERS + 0x08u, 0u);
    put32(LOCAL_TALKER + 0x04u, 0u);
    frames_ready = 2u;
    pump_frames(2u);
    check("voice off sends nothing and drains the microphone", sent_count == 0u && frames_ready == 0u);
    put32(LOCAL_TALKER + 0x04u, 1u);
    peer_b_opus = false;
    frames_ready = 2u;
    pump_frames(2u);
    check("a legacy peer keeps the game's voice", sent_count == 0u);
    peer_b_opus = true;
    hidden = true;
    frames_ready = 2u;
    pump_frames(2u);
    check("a hidden rollback frame does nothing", sent_count == 0u && frames_ready == 2u);
    hidden = false;
    put_mask(0.192f, -1.0f, -1.0f, 0.697f); /* a masked voice still goes out */
    pump_frames(2u);
    check("a masked voice is sent", sent_count >= 1u);
    put_mask(-1.0f, -1.0f, -1.0f, -1.0f);

    /* --- two players on one remote console share its INA --- */
    {
        const uint32_t second = REMOTE_TALKER + 0x1cu, member_second = 0x00800300u;
        put32(0x00f099ecu, 3u);
        put32(0x00f192b0u, member_second);
        put64(member_second, 0x3333u);
        put32(member_second + 0x18u, ina_of(2u));
        put32(second, 1u);
        put32(second + 0x04u, 0u);
        put64(second + 0x08u, 0x3333u);
        sent_count = 0u;
        const unsigned read_before = frames_read;
        frames_ready = 2u;
        pump_frames(2u);
        check("a shared INA gets each frame once", sent_count != 0u && sent_count == frames_read - read_before);
        clear_output();
        put32(REMOTE_TALKER + 0x04u, 1u); /* the first player is muted, the second is not */
        deliver(ina_of(2u), 400u, loud_opus, loud_size);
        deliver(ina_of(2u), 401u, loud_opus, loud_size);
        pump_frames(1u);
        check("muting one player leaves the other on the console audible", submits[PEER_SLOT] == 1u);
        put32(second + 0x04u, 1u);
        clear_output();
        deliver(ina_of(2u), 410u, loud_opus, loud_size);
        deliver(ina_of(2u), 411u, loud_opus, loud_size);
        sent_count = 0u;
        frames_ready = 2u;
        pump_frames(4u);
        check("muting both drops the console", submits[PEER_SLOT] == 0u && sent_count == 0u);
        put32(REMOTE_TALKER + 0x04u, 0u);
        put32(second, 0u);
        put32(0x00f099ecu, 2u);
    }

    /* --- the voice settings preview --- */
    clear_output();
    put32(0x00f24b00u, 1u);
    put32(0x00f24cbcu, 1u);
    frames_ready = 3u;
    pump_frames(3u);
    check("the preview plays the encoded voice locally", recomp_live_voice_preview_active() &&
        submits[PREVIEW_SLOT] == 3u);
    put32(0x00f24b00u, 0u);
    pump_frames(20u);
    check("leaving the page ends the preview and resets its slot", !recomp_live_voice_preview_active() &&
        resets[PREVIEW_SLOT] == 1u);

    /* --- off mid-session, then back on --- */
    clear_output();
    sent_count = 0u;
    put32(0x00f24b00u, 1u);
    put32(0x00f24cbcu, 1u);
    frames_ready = 1u;
    deliver(ina_of(2u), 500u, loud_opus, loud_size);
    deliver(ina_of(2u), 501u, loud_opus, loud_size);
    pump_frames(1u);
    check("before off: preview and talker play", recomp_live_voice_preview_active() &&
        submits[PREVIEW_SLOT] == 1u && submits[PEER_SLOT] == 1u);
    const unsigned sent_before_off = sent_count;
    voice_off = true;
    frames_ready = 2u;
    deliver(ina_of(2u), 502u, loud_opus, loud_size);
    deliver(ina_of(2u), 503u, loud_opus, loud_size);
    pump_frames(2u);
    check("off: the microphone closes and nothing is sent", !capture_open && sent_count == sent_before_off &&
        frames_ready == 2u);
    check("off: the preview ends and its slot resets", !recomp_live_voice_preview_active() &&
        resets[PREVIEW_SLOT] == 1u);
    check("off: the talker stops at once and its slot resets", resets[PEER_SLOT] == 1u);
    check("off: arriving frames are dropped unheard", inbox_head == inbox_count && submits[PEER_SLOT] == 1u &&
        submits[PREVIEW_SLOT] == 1u);
    voice_off = false;
    put32(0x00f24b00u, 0u);
    pump_frames(2u);
    check("back on: the microphone reopens and sends", capture_open && frames_ready == 0u &&
        sent_count > sent_before_off);
    deliver(ina_of(2u), 510u, loud_opus, loud_size);
    deliver(ina_of(2u), 511u, loud_opus, loud_size);
    pump_frames(1u);
    check("back on: the talker is heard again", submits[PEER_SLOT] == 2u);
    pump_frames(20u);

    /* --- the engine stops with the game's --- */
    put32(0x00f24ae8u, 0u);
    pump_frames(1u);
    check("the microphone closes when the XHV engine stops", !capture_open);
    check("no preview without the engine", !recomp_live_voice_preview_active());

    opus_encoder_destroy(encoder);
    recomp_live_voice_reset();
    check("reset withdraws the Opus offer", !transport_opus);
    if (failures == 0) printf("live_voice: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
