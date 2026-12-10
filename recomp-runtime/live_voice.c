/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host Opus voice chat (live_voice.h). The packets ride live_transport.c's
   kind-4 datagrams; this file owns the codec, the Voice Mask, the jitter
   buffers and the host voice slots. */
#include "live_voice.h"

#include "audio_output.h"
#include "dsound_buffer_adapter.h"
#include "kernel_abi.h"
#include "live_session.h"
#include "live_transport.h"
#include "voice_capture.h"
#include "voice_mask_dsp.h"
#include "xvoice_adapter.h"

#include <opus.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Verified retail DOA2.xbe addresses (SHA-256 30d5bd3f...8a0c, base 0x10000). */
enum {
    XHV_ENGINE = 0x00f24ae8u,     /* the XHV engine, 0 while voice is off */
    LOOPBACK_MODE = 0x00f24b00u,  /* 1 on the voice settings pages */
    VOICE_MASK = 0x00f24b44u,     /* g_voice_mask: spec, pitch, whisper, robot */
    ACTIVE_PORT = 0x00f24b60u,    /* the local talker's port, -1 for none */
    LOCAL_TALKERS = 0x00f24b78u,  /* g_local_talkers, one per port */
    LOCAL_TALKER_BYTES = 0x20u,
    LOCAL_TALKER_VOICE_ON = 0x04u, /* 1: xhv_local_chat_data_ready (0x2a6e40) sends */
    LOCAL_PORTS = 4u,
    REMOTE_TALKERS = 0x00f24bf8u, /* g_remote_talkers */
    REMOTE_TALKER_BYTES = 0x1cu,
    REMOTE_TALKER_COUNT = 7u,
    REMOTE_TALKER_MUTED = 0x04u,
    REMOTE_TALKER_XUID = 0x08u,
    LOOPBACK_TALKER = 0x00f24cbcu, /* the record after them: the voice settings preview */
    SESSION_PLAYERS = 0x00f192a8u, /* g_session_player_record_ptrs */
    SESSION_PLAYER_COUNT = 0x00f099ecu,
    SESSION_SLOTS = 8u,
    SESSION_PLAYER_INA = 0x18u,
    ONLINE_LOGON_USERS = 0x00f1d2e8u, /* g_online_logon_users: XONLINE_USER, 0x70 each */
    ONLINE_USER_INDEX = 0x00f1cb0cu,
    ONLINE_USER_BYTES = 0x70u,
    ONLINE_USER_FLAGS = 0x08u,
    VOICE_NOT_ALLOWED = 0x00010000u,
};

enum {
    VOICE_RATE = 48000,
    FRAME_SAMPLES = 960, /* 20 ms */
    FRAME_MS = 20u,
    PACKET_HEAD = 3u,    /* [version 1][u16 BE sequence] */
    PACKET_BYTES = 512u, /* the transport's limit */
    BITRATE = 24000,
    JITTER_FRAMES = 8u,
    START_FRAMES = 2u,     /* 40 ms buffered starts playback */
    START_WAIT_MS = 60u,   /* or one frame this old */
    MAX_BUFFERED = 5u,     /* more is latency: skip to the newest 3 */
    MAX_CONCEALED = 3u,    /* 60 ms of FEC or PLC, then stop */
    SILENCE_RESET_MS = 250u,
    TALKING_MS = 200u,
    CAPTURE_RETRY_MS = 5000u,
    FRAMES_PER_PUMP = 4u,  /* a 60 Hz pump needs 1 or 2; more catches up a hitch */
    PREVIEW_SLOT = RECOMP_AUDIO_OUTPUT_HOST_VOICE_SLOT_BASE,
};

typedef struct VoiceFrame {
    bool used;
    uint16_t seq;
    uint16_t size;
    uint8_t data[PACKET_BYTES];
} VoiceFrame;

/* One remote runner's playback, keyed by its virtual address. */
typedef struct VoicePeer {
    bool used;
    uint32_t ina;
    OpusDecoder *decoder;
    VoiceFrame frames[JITTER_FRAMES];
    bool playing;
    uint16_t next_seq;
    uint64_t next_ms;
    unsigned concealed;
    uint64_t first_ms; /* the oldest frame waiting while not playing */
    uint64_t heard_ms; /* the last packet */
    uint64_t voice_ms; /* the last frame played from a packet */
    bool dirty;        /* its slot holds audio since the last reset */
} VoicePeer;

static struct {
    bool initialized;
    bool enabled;
    float gain;
    uint64_t now_ms;
    OpusEncoder *encoder;
    OpusDecoder *preview_decoder;
    RecompVoiceMaskDsp mask;
    bool capture_open;
    uint64_t capture_retry_ms;
    bool preview;
    bool preview_dirty;
    uint64_t preview_ms;
    uint16_t seq;
    VoicePeer peers[REMOTE_TALKER_COUNT];
} voice;

static uint32_t guest_u32(uint32_t address)
{
    return *recomp_memory_u32(address);
}

static uint64_t guest_u64(uint32_t address)
{
    uint64_t value;
    memcpy(&value, recomp_memory(address, sizeof value), sizeof value);
    return value;
}

/* Voice Chat is read each pump (recomp_voice_output_off), not here, so turning
   it Off or back on works without a restart. */
static bool codec_is_opus(void)
{
    const char *codec = getenv("RECOMP_VOICE_CODEC");
    return codec == NULL || strcmp(codec, "xhv") != 0;
}

static float volume_gain(void)
{
    const char *text = getenv("RECOMP_VOICE_VOLUME");
    if (text == NULL || text[0] == '\0') return 1.0f;
    char *end = NULL;
    long percent = strtol(text, &end, 10);
    if (end == text) return 1.0f;
    if (percent < 0) percent = 0;
    if (percent > 200) percent = 200;
    return (float)percent / 100.0f;
}

static bool voice_init(void)
{
    if (voice.initialized) return voice.enabled;
    voice.initialized = true;
    if (!codec_is_opus()) {
        fprintf(stderr, "recomp voice: Opus voice off; the game's XHV voice plays\n");
        return false;
    }
    int error = OPUS_OK;
    voice.encoder = opus_encoder_create(VOICE_RATE, 1, OPUS_APPLICATION_VOIP, &error);
    if (error == OPUS_OK) voice.preview_decoder = opus_decoder_create(VOICE_RATE, 1, &error);
    if (error != OPUS_OK) {
        fprintf(stderr, "recomp voice: Opus failed (%s); the game's XHV voice plays\n", opus_strerror(error));
        recomp_live_voice_reset();
        voice.initialized = true;
        return false;
    }
    opus_encoder_ctl(voice.encoder, OPUS_SET_BITRATE(BITRATE));
    opus_encoder_ctl(voice.encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(voice.encoder, OPUS_SET_DTX(1));
    opus_encoder_ctl(voice.encoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(voice.encoder, OPUS_SET_PACKET_LOSS_PERC(10));
    voice.gain = volume_gain();
    voice.enabled = true;
    recomp_live_transport_set_voice_opus(true);
    fprintf(stderr, "recomp voice: Opus 48 kHz voice on (volume %.0f%%)\n", voice.gain * 100.0f);
    return true;
}

/* --- the game's voice state, read only --- */

static bool voice_allowed(void)
{
    const uint32_t users = guest_u32(ONLINE_LOGON_USERS);
    const uint32_t index = guest_u32(ONLINE_USER_INDEX);
    if (users == 0u || index >= LOCAL_PORTS) return false;
    return (guest_u32(users + index * ONLINE_USER_BYTES + ONLINE_USER_FLAGS) & VOICE_NOT_ALLOWED) == 0u;
}

static bool local_voice_on(void)
{
    const uint32_t port = guest_u32(ACTIVE_PORT);
    return port < LOCAL_PORTS && guest_u32(LOCAL_TALKERS + port * LOCAL_TALKER_BYTES + LOCAL_TALKER_VOICE_ON) == 1u;
}

static uint32_t remote_talker(unsigned index)
{
    return REMOTE_TALKERS + index * REMOTE_TALKER_BYTES;
}

static bool remote_talker_open(uint32_t talker)
{
    return guest_u32(talker) == 1u && guest_u32(talker + REMOTE_TALKER_MUTED) == 0u;
}

/* Whether a registered, unmuted remote talker has this XUID. */
static bool remote_xuid_open(uint64_t xuid)
{
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i)
        if (remote_talker_open(remote_talker(i)) && guest_u64(remote_talker(i) + REMOTE_TALKER_XUID) == xuid)
            return true;
    return false;
}

static uint32_t session_member(unsigned slot)
{
    uint32_t count = guest_u32(SESSION_PLAYER_COUNT);
    if (count > SESSION_SLOTS) count = SESSION_SLOTS;
    return slot < count ? guest_u32(SESSION_PLAYERS + 4u * slot) : 0u;
}

static uint32_t session_ina(uint64_t xuid)
{
    for (unsigned slot = 0u; slot < SESSION_SLOTS; ++slot) {
        const uint32_t member = session_member(slot);
        if (member != 0u && guest_u64(member) == xuid) return guest_u32(member + SESSION_PLAYER_INA);
    }
    return 0u;
}

/* Whether a registered, unmuted remote talker sits at this INA. Two players on
   one remote console share it: muting one leaves the other audible. */
static bool remote_ina_open(uint32_t ina)
{
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i)
        if (remote_talker_open(remote_talker(i)) &&
            session_ina(guest_u64(remote_talker(i) + REMOTE_TALKER_XUID)) == ina)
            return true;
    return false;
}

/* --- host output --- */

static void play_pcm(uint32_t slot, int16_t *pcm)
{
    if (voice.gain != 1.0f) {
        for (unsigned i = 0u; i < FRAME_SAMPLES; ++i) {
            const float scaled = (float)pcm[i] * voice.gain;
            pcm[i] = (int16_t)(scaled > 32767.0f ? 32767 : scaled < -32768.0f ? -32768 : (int)scaled);
        }
    }
    recomp_dsound_output_lock();
    recomp_audio_output_submit(slot, (const uint8_t *)pcm, FRAME_SAMPLES * sizeof *pcm, VOICE_RATE, 1u, 16u, 0);
    recomp_dsound_output_unlock();
}

static void reset_slot(uint32_t slot)
{
    recomp_dsound_output_lock();
    recomp_audio_output_reset_voice(slot);
    recomp_dsound_output_unlock();
}

/* --- receiving --- */

static uint32_t peer_slot(const VoicePeer *peer)
{
    return PREVIEW_SLOT + 1u + (uint32_t)(peer - voice.peers);
}

static VoicePeer *peer_find(uint32_t ina)
{
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i)
        if (voice.peers[i].used && voice.peers[i].ina == ina) return &voice.peers[i];
    return NULL;
}

static void peer_drop(VoicePeer *peer)
{
    if (peer->dirty) reset_slot(peer_slot(peer));
    OpusDecoder *decoder = peer->decoder;
    memset(peer, 0, sizeof *peer);
    peer->decoder = decoder; /* kept for the next talker on this slot */
}

static VoicePeer *peer_claim(uint32_t ina)
{
    VoicePeer *peer = peer_find(ina);
    if (peer != NULL) return peer;
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT && peer == NULL; ++i)
        if (!voice.peers[i].used) peer = &voice.peers[i];
    if (peer == NULL) return NULL;
    if (peer->decoder == NULL) {
        int error = OPUS_OK;
        peer->decoder = opus_decoder_create(VOICE_RATE, 1, &error);
        if (error != OPUS_OK) return NULL;
    } else {
        opus_decoder_ctl(peer->decoder, OPUS_RESET_STATE);
    }
    peer->used = true;
    peer->ina = ina;
    return peer;
}

static VoiceFrame *peer_frame(VoicePeer *peer, uint16_t seq)
{
    VoiceFrame *frame = &peer->frames[seq % JITTER_FRAMES];
    return frame->used && frame->seq == seq ? frame : NULL;
}

static unsigned peer_buffered(const VoicePeer *peer, uint16_t *oldest)
{
    unsigned count = 0u;
    for (unsigned i = 0u; i < JITTER_FRAMES; ++i) {
        const VoiceFrame *frame = &peer->frames[i];
        if (!frame->used) continue;
        if (count == 0u || (int16_t)(frame->seq - *oldest) < 0) *oldest = frame->seq;
        ++count;
    }
    return count;
}

static void peer_put(VoicePeer *peer, uint16_t seq, const uint8_t *data, size_t size, uint64_t now)
{
    if (peer->playing) {
        const int16_t ahead = (int16_t)(seq - peer->next_seq);
        if (ahead < 0) return; /* too late to play */
        if (ahead >= (int16_t)JITTER_FRAMES) { /* a jump: start over from this frame */
            peer->playing = false;
            memset(peer->frames, 0, sizeof peer->frames);
        }
    }
    uint16_t oldest = 0u;
    if (!peer->playing && peer_buffered(peer, &oldest) == 0u) peer->first_ms = now;
    VoiceFrame *frame = &peer->frames[seq % JITTER_FRAMES];
    frame->used = true;
    frame->seq = seq;
    frame->size = (uint16_t)size;
    memcpy(frame->data, data, size);
    peer->heard_ms = now;
}

static void receive_packets(uint64_t now)
{
    uint8_t packet[PACKET_BYTES];
    uint32_t ina = 0u;
    int size;
    while ((size = recomp_live_transport_voice_receive(&ina, packet, sizeof packet)) >= 0) {
        if (size <= (int)PACKET_HEAD || packet[0] != 1u || !voice_allowed()) continue;
        if (ina == 0u || !remote_ina_open(ina)) continue;
        VoicePeer *peer = peer_claim(ina);
        if (peer == NULL) continue;
        const uint16_t seq = (uint16_t)(packet[1] << 8 | packet[2]);
        peer_put(peer, seq, packet + PACKET_HEAD, (size_t)size - PACKET_HEAD, now);
    }
}

static void peer_play(VoicePeer *peer, uint64_t now)
{
    uint16_t oldest = 0u;
    const unsigned buffered = peer_buffered(peer, &oldest);
    if (!peer->playing && buffered != 0u && (buffered >= START_FRAMES || now >= peer->first_ms + START_WAIT_MS)) {
        if (now > peer->voice_ms + SILENCE_RESET_MS) opus_decoder_ctl(peer->decoder, OPUS_RESET_STATE);
        peer->playing = true;
        peer->next_seq = oldest;
        peer->next_ms = now;
        peer->concealed = 0u;
    }
    if (peer->playing && buffered > MAX_BUFFERED) {
        for (unsigned left = buffered; left > 3u; ++peer->next_seq) {
            VoiceFrame *frame = peer_frame(peer, peer->next_seq);
            if (frame != NULL) {
                frame->used = false;
                --left;
            }
        }
    }
    while (peer->playing && now >= peer->next_ms) {
        int16_t pcm[FRAME_SAMPLES];
        int decoded;
        VoiceFrame *frame = peer_frame(peer, peer->next_seq);
        if (frame != NULL) {
            decoded = opus_decode(peer->decoder, frame->data, frame->size, pcm, FRAME_SAMPLES, 0);
            frame->used = false;
            peer->concealed = 0u;
            peer->voice_ms = now;
        } else if (peer->concealed < MAX_CONCEALED) {
            const VoiceFrame *next = peer_frame(peer, (uint16_t)(peer->next_seq + 1u));
            decoded = next != NULL ? opus_decode(peer->decoder, next->data, next->size, pcm, FRAME_SAMPLES, 1)
                                   : opus_decode(peer->decoder, NULL, 0, pcm, FRAME_SAMPLES, 0);
            ++peer->concealed;
        } else {
            peer->playing = false; /* the talker stopped, or the line dropped */
            break;
        }
        if (decoded == FRAME_SAMPLES) {
            play_pcm(peer_slot(peer), pcm);
            peer->dirty = true;
        }
        ++peer->next_seq;
        peer->next_ms += FRAME_MS;
        if (now > peer->next_ms + 5u * FRAME_MS) peer->next_ms = now; /* a hitch: no burst */
    }
    /* A drained slot would report underruns until the next talk spurt. */
    if (!peer->playing && peer->dirty && now > peer->heard_ms + SILENCE_RESET_MS) {
        reset_slot(peer_slot(peer));
        peer->dirty = false;
    }
}

/* --- sending --- */

static void send_to_talkers(const uint8_t *packet, size_t size)
{
    if (!voice_allowed()) return;
    /* Players sharing a remote console share its INA: it needs each frame once. */
    uint32_t sent[REMOTE_TALKER_COUNT];
    unsigned sent_count = 0u;
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i) {
        const uint32_t talker = remote_talker(i);
        if (!remote_talker_open(talker)) continue;
        const uint32_t ina = session_ina(guest_u64(talker + REMOTE_TALKER_XUID));
        bool seen = false;
        for (unsigned j = 0u; j < sent_count; ++j) seen = seen || sent[j] == ina;
        if (ina == 0u || seen) continue;
        sent[sent_count++] = ina;
        if (recomp_live_transport_peer_opus(ina)) (void)recomp_live_transport_voice_send(ina, packet, size);
    }
}

static void send_captured(uint64_t now)
{
    if (!voice.capture_open) {
        if (now < voice.capture_retry_ms) return;
        voice.capture_open = recomp_voice_capture_host_open();
        if (!voice.capture_open) {
            voice.capture_retry_ms = now + CAPTURE_RETRY_MS;
            return;
        }
    }
    const bool talking = local_voice_on();
    RecompVoiceMask mask;
    memcpy(&mask, recomp_memory(VOICE_MASK, sizeof mask), sizeof mask);
    int16_t pcm[FRAME_SAMPLES];
    for (unsigned n = 0u; n < FRAMES_PER_PUMP && recomp_voice_capture_host_read(pcm, FRAME_SAMPLES) == FRAME_SAMPLES;
         ++n) {
        if (!talking) { /* the game is not sending: drop the microphone's audio */
            recomp_voice_mask_reset(&voice.mask); /* the next spurt starts clean, not on this one's tail */
            continue;
        }
        recomp_voice_mask_process(&voice.mask, &mask, pcm, FRAME_SAMPLES);
        uint8_t packet[PACKET_BYTES];
        const opus_int32 size = opus_encode(voice.encoder, pcm, FRAME_SAMPLES, packet + PACKET_HEAD,
            (opus_int32)(sizeof packet - PACKET_HEAD));
        if (size <= 0) continue;
        if (voice.preview) {
            int16_t heard[FRAME_SAMPLES];
            if (opus_decode(voice.preview_decoder, packet + PACKET_HEAD, size, heard, FRAME_SAMPLES, 0) == FRAME_SAMPLES) {
                play_pcm(PREVIEW_SLOT, heard);
                voice.preview_dirty = true;
                voice.preview_ms = now;
            }
        }
        if (size <= 2) continue; /* DTX: silence costs nothing on the wire */
        ++voice.seq;
        packet[0] = 1u;
        packet[1] = (uint8_t)(voice.seq >> 8);
        packet[2] = (uint8_t)voice.seq;
        send_to_talkers(packet, PACKET_HEAD + (size_t)size);
    }
}

static void drop_playback(void)
{
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i)
        if (voice.peers[i].used) peer_drop(&voice.peers[i]);
    if (voice.preview_dirty) reset_slot(PREVIEW_SLOT);
    voice.preview_dirty = false;
    voice.preview = false;
}

void recomp_live_voice_pump(uint64_t now_ms)
{
    if (!voice_init() || recomp_live_rollback_hidden()) return;
    voice.now_ms = now_ms;
    const bool off = recomp_voice_output_off();
    if (guest_u32(XHV_ENGINE) == 0u || off) {
        if (voice.capture_open) recomp_voice_capture_host_close();
        voice.capture_open = false;
        voice.capture_retry_ms = 0u;
        drop_playback();
        /* Heard nothing while off: no backlog plays when voice comes back on. */
        uint8_t packet[PACKET_BYTES];
        uint32_t ina = 0u;
        while (off && recomp_live_transport_voice_receive(&ina, packet, sizeof packet) >= 0) {}
        return;
    }
    voice.preview = guest_u32(LOOPBACK_MODE) == 1u && guest_u32(LOOPBACK_TALKER) != 0u;
    send_captured(now_ms);
    receive_packets(now_ms);
    const bool allowed = voice_allowed();
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i) {
        VoicePeer *peer = &voice.peers[i];
        if (!peer->used) continue;
        if (!allowed || !remote_ina_open(peer->ina)) peer_drop(peer); /* left, unregistered or muted */
        else peer_play(peer, now_ms);
    }
    if (voice.preview_dirty && now_ms > voice.preview_ms + SILENCE_RESET_MS) {
        reset_slot(PREVIEW_SLOT);
        voice.preview_dirty = false;
    }
}

void recomp_live_voice_reset(void)
{
    if (voice.capture_open) recomp_voice_capture_host_close();
    if (voice.encoder != NULL) opus_encoder_destroy(voice.encoder);
    if (voice.preview_decoder != NULL) opus_decoder_destroy(voice.preview_decoder);
    for (unsigned i = 0u; i < REMOTE_TALKER_COUNT; ++i)
        if (voice.peers[i].decoder != NULL) opus_decoder_destroy(voice.peers[i].decoder);
    if (voice.enabled) recomp_live_transport_set_voice_opus(false);
    memset(&voice, 0, sizeof voice);
}

bool recomp_live_voice_preview_active(void)
{
    return voice.enabled && voice.preview;
}

bool recomp_live_voice_talking(uint64_t xuid, uint32_t *talking)
{
    /* In a rollback session the answer must replay the same: the game's own. */
    if (!voice.enabled || recomp_live_rollback_active() || xuid == 0u || talking == NULL || !remote_xuid_open(xuid))
        return false;
    const uint32_t ina = session_ina(xuid);
    if (ina == 0u || !recomp_live_transport_peer_opus(ina)) return false;
    const VoicePeer *peer = peer_find(ina);
    *talking = peer != NULL && peer->voice_ms != 0u && voice.now_ms <= peer->voice_ms + TALKING_MS ? 1u : 0u;
    return true;
}
