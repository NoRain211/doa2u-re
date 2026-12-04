// SPDX-License-Identifier: GPL-3.0-or-later
/* SDL3 host audio backend (macOS/Linux). Mirrors audio_output_xaudio2.cpp:
   one SDL_AudioStream per guest voice, a small silence cushion on start or
   starvation, and an inaudible pitch trim that holds that cushion against the
   device's real consumption rate.

   XAudio2 sends each voice through an output matrix to the master and, when
   wet, to an I3DL2 reverb submix. Here every voice is converted to float
   for the device's speaker count with its dry matrix on the way in, and its
   wet half goes to a stereo twin stream on a second logical device whose
   post-mix callback runs the reverb (audio_reverb.h) over the summed wet
   signal, as the submix does. */
#include "audio_matrix_ramp.h"
#include "audio_output.h"
#include "audio_output_common.h"
#include "audio_reverb.h"
#include "dsound_hrtf.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kVoiceCount = RECOMP_AUDIO_OUTPUT_SLOTS;
constexpr float kMaxQueueMs = 250.0f;
constexpr uint32_t kMaxBufferBytes = 160000;
constexpr uint32_t kMinSampleRate = 1000;
constexpr uint32_t kMaxSampleRate = 200000;
/* XAudio2's per-matrix-entry limit (XAUDIO2_MAX_VOLUME_LEVEL). */
constexpr float kMaxVolumeLevel = 16777216.0f;
/* Silence queued ahead of a new or starved voice so producer jitter (pump
   wakeups, game-thread hitches) is absorbed instead of heard as gaps. */
constexpr uint32_t kPrerollMs = 50;
/* The producer follows the host monotonic clock; the device follows its own
   crystal. Each voice trims its pitch by at most this much to stay level. */
constexpr float kRateTrim = 0.01f;
constexpr int kOutputRate = 48000;
constexpr uint32_t kMixChunkFrames = 512;
constexpr uint32_t kMaxCaptureSeconds = 60;

struct VoiceRouting {
    uint32_t channels;
    float dry[3 * 6], wet[3 * 2];
};

struct SdlVoice {
    SDL_AudioStream *stream;
    SDL_AudioStream *wet_stream;  // routed voices with a wet send only
    uint32_t sample_rate, channels;
    float ratio, level_ms;
    RecompMatrixRamp dry, wet;  // the voice's matrices times its gain
    uint64_t bytes_submitted;
};

std::mutex audio_mutex;
std::atomic<SDL_AudioDeviceID> audio_device{0};
SDL_AudioDeviceID reverb_device;
std::atomic<uint32_t> device_speakers{0}; /* open master's speaker count; 0 while closed */
float master_gain = 1.0f;
SdlVoice voices[kVoiceCount];
VoiceRouting routing[kVoiceCount];
bool reported_nonzero[kVoiceCount];
bool attempted, summary_printed, reverb_ready;
std::atomic<bool> muted{false};
std::atomic<std::thread::id> owner_thread{};

/* Reverb lifetime is owned by openReverbDevice()/shutdown() while reverb_device
   is closed; parameter updates hand off to reverbPostmix without blocking RT. */
std::mutex reverb_param_mutex;
RecompAudioReverb pending_reverb{};
std::atomic<bool> reverb_dirty{false};
RecompAudioReverbState *reverb;
RecompXtalk xtalk;

unsigned long long submitted_buffers, submitted_bytes, nonzero_buffers;
unsigned long long dropped_buffers, underruns, voice_resets;
unsigned long long reverb_updates, routing_updates;

/* RECOMP_AUDIO_CAPTURE=<file.wav> (or the older RECOMP_AUDIO_DUMP) buffers the
   dry device mix in memory during RT callbacks and flushes on shutdown. */
FILE *dump_file;
std::vector<float> dump_samples;
std::atomic<size_t> dump_written{0};
int dump_channels, dump_rate;

void writeWavHeader(FILE *file, uint32_t data_bytes, int channels, int rate)
{
    auto u32 = [file](uint32_t v) { std::fwrite(&v, 4, 1, file); };
    auto u16 = [file](uint16_t v) { std::fwrite(&v, 2, 1, file); };
    std::fseek(file, 0, SEEK_SET);
    std::fwrite("RIFF", 1, 4, file); u32(36 + data_bytes);
    std::fwrite("WAVEfmt ", 1, 8, file); u32(16);
    u16(3); /* IEEE float */
    u16(static_cast<uint16_t>(channels)); u32(static_cast<uint32_t>(rate));
    u32(static_cast<uint32_t>(rate * channels * 4));
    u16(static_cast<uint16_t>(channels * 4)); u16(32);
    std::fwrite("data", 1, 4, file); u32(data_bytes);
}

void SDLCALL dumpPostmix(void *, const SDL_AudioSpec *spec, float *buffer, int buflen)
{
    if (!dump_file || buflen <= 0 || spec->channels != dump_channels || spec->freq != dump_rate) return;
    const size_t count = static_cast<size_t>(buflen) / sizeof(float);
    const size_t pos = dump_written.load(std::memory_order_relaxed);
    if (pos >= dump_samples.size()) return;
    const size_t copy = std::min(count, dump_samples.size() - pos);
    std::memcpy(dump_samples.data() + pos, buffer, copy * sizeof(float));
    dump_written.store(pos + copy, std::memory_order_release);
}

/* The wet device's mix is the reverb input; the callback replaces it with
   the reverb output, which SDL then adds to the dry device's mix. SDL hands
   every logical device the physical device's spec, so a 5.1 master gives
   this stereo device six channels: the wet pair sits in FL/FR (SDL's stereo
   upmix) and the return goes back there, as XAudio2's reverb submix does. */
void SDLCALL reverbPostmix(void *, const SDL_AudioSpec *spec, float *buffer, int buflen)
{
    if (buflen <= 0) return;
    const int channels = spec->channels;
    if (reverb == nullptr || channels < 2) {
        std::memset(buffer, 0, static_cast<size_t>(buflen));
        return;
    }
    if (reverb_dirty.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(reverb_param_mutex, std::try_to_lock);
        if (lock.owns_lock()) {
            const RecompAudioReverb params = pending_reverb;
            reverb_dirty.store(false, std::memory_order_relaxed);
            lock.unlock();
            recomp_audio_reverb_set_i3dl2(reverb, &params);
        }
    }
    const int total_frames = buflen / static_cast<int>(sizeof(float)) / channels;
    if (channels == 2) {
        recomp_audio_reverb_process(reverb, buffer, total_frames);
        /* shortcut: the 11-sample delay and pole assume 48 kHz; resample for other device rates. */
        recomp_xtalk_process_block(&xtalk, buffer, static_cast<uint32_t>(total_frames));
        return;
    }
    float stereo[kMixChunkFrames * 2];
    for (int done = 0; done < total_frames;) {
        const int chunk = std::min(total_frames - done, static_cast<int>(kMixChunkFrames));
        float *chunk_buf = buffer + static_cast<size_t>(done) * static_cast<size_t>(channels);
        for (int i = 0; i < chunk; ++i) {
            stereo[i * 2] = chunk_buf[i * channels];
            stereo[i * 2 + 1] = chunk_buf[i * channels + 1];
        }
        recomp_audio_reverb_process(reverb, stereo, chunk);
        recomp_xtalk_process_block(&xtalk, stereo, static_cast<uint32_t>(chunk));
        std::memset(chunk_buf, 0, static_cast<size_t>(chunk) * static_cast<size_t>(channels) * sizeof(float));
        for (int i = 0; i < chunk; ++i) {
            chunk_buf[i * channels] = stereo[i * 2];
            chunk_buf[i * channels + 1] = stereo[i * 2 + 1];
        }
        done += chunk;
    }
}

/* An unrouted voice (hit sounds, movie audio) gets the matrix SDL's own channel
   conversion would apply, so its volume changes ramp like a routed voice's. */
VoiceRouting defaultRouting(uint32_t channels, uint32_t speakers)
{
    VoiceRouting route{};
    route.channels = channels;
    /* Only mono and stereo voices go unrouted today; the 2.1 rows keep SDL's
       mapping should submit ever take one, as it accepts up to 3 channels. */
    const float front = channels == 3 && speakers == 2 ? 0.8f : 1.0f;
    for (uint32_t speaker = 0; speaker < 2; ++speaker)
        route.dry[(channels == 1 ? 0 : speaker) + speaker * channels] = front;
    if (channels == 3 && speakers == 2) route.dry[2] = route.dry[2 + channels] = 0.2f;
    if (channels == 3 && speakers == 6) route.dry[2 + 3 * channels] = 1.0f;
    return route;
}

void dropBuffer(uint32_t slot, const char *reason)
{
    ++dropped_buffers;
    if (dropped_buffers <= 4 || (dropped_buffers & (dropped_buffers - 1)) == 0) {
        std::fprintf(stderr, "[audio-output] dropped=%llu slot=%u reason=%s\n",
            dropped_buffers, slot, reason);
    }
}

void destroyVoice(SdlVoice &voice)
{
    if (voice.stream) SDL_DestroyAudioStream(voice.stream);
    if (voice.wet_stream) SDL_DestroyAudioStream(voice.wet_stream);
    voice = {};
}

void decodeChunk(const uint8_t *pcm, uint32_t samples, uint32_t bits, float *out)
{
    if (bits == 16) {
        for (uint32_t i = 0u; i < samples; ++i) {
            int16_t v;
            std::memcpy(&v, pcm + i * 2u, sizeof v);
            out[i] = v * (1.0f / 32768.0f);
        }
    } else if (bits == 32) {
        std::memcpy(out, pcm, static_cast<size_t>(samples) * sizeof(float));
    } else {
        for (uint32_t i = 0u; i < samples; ++i)
            out[i] = (static_cast<int>(pcm[i]) - 128) * (1.0f / 128.0f);
    }
}

void mixFrame(float *dst, const float *src, uint32_t channels, const float *matrix, uint32_t speakers)
{
    for (uint32_t d = 0u; d < speakers; ++d) {
        float sum = src[0] * matrix[d * channels];
        for (uint32_t s = 1u; s < channels; ++s) sum += src[s] * matrix[s + d * channels];
        dst[d] = sum;
    }
}

/* Applies an easing output matrix to a decoded float chunk. */
void mixChunk(const float *src, uint32_t frames, uint32_t channels,
    const RecompMatrixRamp &ramp, uint32_t speakers, float *out)
{
    const uint32_t ease_frames = ramp.elapsed < ramp.length
        ? std::min(frames, ramp.length - ramp.elapsed) : 0u;
    float eased[RecompMatrixRamp::kEntries];
    for (uint32_t frame = 0u; frame < ease_frames; ++frame) {
        for (uint32_t i = 0u; i < channels * speakers; ++i) eased[i] = ramp.atFrame(i, frame);
        mixFrame(out + frame * speakers, src + frame * channels, channels, eased, speakers);
    }
    for (uint32_t frame = ease_frames; frame < frames; ++frame)
        mixFrame(out + frame * speakers, src + frame * channels, channels, ramp.to, speakers);
}

SDL_AudioStream *openStream(SDL_AudioDeviceID device, SDL_AudioFormat format, uint32_t channels,
    uint32_t sample_rate)
{
    SDL_AudioSpec source{};
    source.format = format;
    source.channels = static_cast<int>(channels);
    source.freq = static_cast<int>(sample_rate);
    SDL_AudioStream *stream = SDL_CreateAudioStream(&source, nullptr);
    if (stream != nullptr && !SDL_BindAudioStream(device, stream)) {
        SDL_DestroyAudioStream(stream);
        stream = nullptr;
    }
    return stream;
}

bool putData(SdlVoice &voice, uint32_t slot, const void *dry, uint32_t dry_bytes,
    const void *wet, uint32_t wet_bytes)
{
    if (!SDL_PutAudioStreamData(voice.stream, dry, static_cast<int>(dry_bytes)) ||
        (voice.wet_stream != nullptr &&
         !SDL_PutAudioStreamData(voice.wet_stream, wet, static_cast<int>(wet_bytes)))) {
        dropBuffer(slot, "put-data");
        return false;
    }
    voice.bytes_submitted += dry_bytes;
    return true;
}

bool putSilence(SdlVoice &voice, uint32_t slot, uint32_t frames, uint32_t speakers)
{
    static const float zeros[kMixChunkFrames * 6] = {};
    while (frames > 0u) {
        const uint32_t chunk = std::min(frames, kMixChunkFrames);
        if (!putData(voice, slot, zeros, chunk * speakers * 4u, zeros, chunk * 2u * 4u)) return false;
        frames -= chunk;
    }
    return true;
}

bool openReverbDevice(const RecompAudioReverb &initial)
{
    if (reverb_device != 0) return true;
    const SDL_AudioSpec want{SDL_AUDIO_F32, 2, kOutputRate};
    reverb_device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want);
    if (reverb_device == 0) {
        std::fprintf(stderr, "[audio-output] reverb device failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetAudioDeviceGain(reverb_device, master_gain);
    SDL_AudioSpec spec{};
    SDL_GetAudioDeviceFormat(reverb_device, &spec, nullptr);
    reverb = recomp_audio_reverb_create(spec.freq > 0 ? spec.freq : kOutputRate);
    if (reverb != nullptr) recomp_audio_reverb_set_i3dl2(reverb, &initial);
    xtalk = {};
    reverb_dirty.store(false, std::memory_order_relaxed);
    if (reverb == nullptr || !SDL_SetAudioPostmixCallback(reverb_device, reverbPostmix, nullptr)) {
        std::fprintf(stderr, "[audio-output] reverb unavailable: %s\n", SDL_GetError());
        SDL_CloseAudioDevice(reverb_device);
        reverb_device = 0;
        recomp_audio_reverb_destroy(reverb);
        reverb = nullptr;
        return false;
    }
    SDL_ResumeAudioDevice(reverb_device);
    std::fprintf(stderr, "[audio-output] reverb ready freq=%d\n", spec.freq);
    return true;
}

void initializeLocked()
{
    if (attempted) return;
    attempted = true;
    muted.store(false, std::memory_order_relaxed);
    owner_thread = std::this_thread::get_id();

    double gain = 1.0;
    const int parsed = recomp_audio_parse_gain(std::getenv("RECOMP_AUDIO_GAIN"), &gain);
    if (parsed < 0) return;
    if (parsed == 0) {
        muted.store(true, std::memory_order_relaxed);
        return;
    }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "[audio-output] SDL audio init failed: %s\n", SDL_GetError());
        return;
    }
    /* Float output keeps headroom while SDL sums voices; it is CoreAudio's
       native format, so no extra integer conversion stage is added. */
    const uint32_t speakers = recomp_audio_output_speakers();
    const SDL_AudioSpec want{SDL_AUDIO_F32, static_cast<int>(speakers), kOutputRate};
    const SDL_AudioDeviceID dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want);
    if (dev == 0) {
        std::fprintf(stderr, "[audio-output] SDL open audio device failed: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return;
    }
    audio_device.store(dev, std::memory_order_release);
    master_gain = static_cast<float>(gain);
    device_speakers.store(speakers, std::memory_order_relaxed);
    SDL_SetAudioDeviceGain(dev, master_gain);

    SDL_AudioSpec spec{};
    int frames = 0;
    SDL_GetAudioDeviceFormat(dev, &spec, &frames);
    const char *capture_path = std::getenv("RECOMP_AUDIO_CAPTURE");
    const char *dump_path = capture_path ? capture_path : std::getenv("RECOMP_AUDIO_DUMP");
    if (dump_path && *dump_path) {
        dump_file = std::fopen(dump_path, capture_path ? "wbx" : "wb");
        if (dump_file) {
            dump_channels = spec.channels;
            dump_rate = spec.freq;
            dump_written.store(0, std::memory_order_relaxed);
            const size_t cap_samples = static_cast<size_t>(kMaxCaptureSeconds) *
                static_cast<size_t>(dump_rate > 0 ? dump_rate : kOutputRate) *
                static_cast<size_t>(dump_channels > 0 ? dump_channels : 2);
            try {
                dump_samples.resize(cap_samples);
                writeWavHeader(dump_file, 0, dump_channels, dump_rate);
                SDL_SetAudioPostmixCallback(dev, dumpPostmix, nullptr);
            } catch (const std::bad_alloc &) {
                std::fprintf(stderr, "[audio-output] capture disabled: allocation failed\n");
                std::fclose(dump_file);
                std::remove(dump_path);
                dump_file = nullptr;
            }
        }
    }
    SDL_ResumeAudioDevice(dev);
    std::fprintf(stderr,
        "[audio-output] initialized backend=sdl3 master_gain=%.6f driver=%s "
        "freq=%d channels=%d format=0x%04x frames=%d\n",
        gain, SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown",
        spec.freq, spec.channels, static_cast<unsigned>(spec.format), frames);
}

} // namespace

extern "C" uint32_t recomp_audio_output_speakers(void)
{
    const uint32_t open_speakers = device_speakers.load(std::memory_order_relaxed);
    if (open_speakers != 0u) return open_speakers;
    const char *surround = std::getenv("RECOMP_AUDIO_SURROUND");
    return surround && std::strcmp(surround, "0") != 0 ? 6u : 2u;
}

extern "C" int recomp_audio_output_on_owner_thread(void)
{
    const std::thread::id owner = owner_thread.load(std::memory_order_relaxed);
    return owner == std::thread::id{} || owner == std::this_thread::get_id();
}

extern "C" int recomp_audio_output_enabled(void)
{
    return audio_device.load(std::memory_order_acquire) != 0 ? 1 : 0;
}

extern "C" int recomp_audio_output_ready(void)
{
    return (recomp_audio_output_enabled() || muted.load(std::memory_order_relaxed)) ? 1 : 0;
}

extern "C" void recomp_audio_output_initialize(void)
{
    std::lock_guard<std::mutex> lock(audio_mutex);
    initializeLocked();
}

extern "C" void recomp_audio_output_shutdown(void)
{
    if (!recomp_audio_output_on_owner_thread()) {
        std::fprintf(stderr, "[audio-output] shutdown deferred to owner thread\n");
        return;
    }
    std::lock_guard<std::mutex> lock(audio_mutex);
    if (summary_printed) return;
    for (auto &voice : voices) destroyVoice(voice);
    std::memset(static_cast<void *>(routing), 0, sizeof routing);
    if (reverb_device != 0) {
        SDL_CloseAudioDevice(reverb_device);
        reverb_device = 0;
    }
    recomp_audio_reverb_destroy(reverb);
    reverb = nullptr;
    xtalk = {};
    reverb_dirty.store(false, std::memory_order_relaxed);
    reverb_ready = false;
    const SDL_AudioDeviceID dev = audio_device.exchange(0, std::memory_order_acq_rel);
    if (dev != 0) {
        SDL_CloseAudioDevice(dev);
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    device_speakers.store(0u, std::memory_order_relaxed);
    master_gain = 1.0f;
    if (dump_file) {
        const size_t written = dump_written.load(std::memory_order_acquire);
        if (!dump_samples.empty() && written >= dump_samples.size()) {
            std::fprintf(stderr, "[audio-output] capture truncated at %u seconds\n", kMaxCaptureSeconds);
        }
        const uint32_t data_bytes = static_cast<uint32_t>(written * sizeof(float));
        writeWavHeader(dump_file, data_bytes, dump_channels, dump_rate);
        if (written > 0) std::fwrite(dump_samples.data(), sizeof(float), written, dump_file);
        std::fclose(dump_file);
        dump_file = nullptr;
        dump_samples.clear();
        dump_samples.shrink_to_fit();
        dump_written.store(0, std::memory_order_relaxed);
    }
    attempted = true;
    muted.store(false, std::memory_order_relaxed);
    summary_printed = true;
    std::fprintf(stderr,
        "[audio-output] summary submitted_buffers=%llu submitted_bytes=%llu "
        "nonzero_buffers=%llu dropped_buffers=%llu underruns=%llu voice_resets=%llu "
        "reverb_updates=%llu routing_updates=%llu\n",
        submitted_buffers, submitted_bytes, nonzero_buffers, dropped_buffers,
        underruns, voice_resets, reverb_updates, routing_updates);
}

extern "C" void recomp_audio_output_test_reset(void)
{
    std::lock_guard<std::mutex> lock(audio_mutex);
    attempted = false;
    summary_printed = false;
    device_speakers.store(0u, std::memory_order_relaxed);
    master_gain = 1.0f;
    owner_thread = std::thread::id{};
}

extern "C" void recomp_audio_output_test_reverb_postmix(int channels, int freq, float *buffer, int bytes)
{
    const SDL_AudioSpec spec{SDL_AUDIO_F32, channels, freq};
    reverbPostmix(nullptr, &spec, buffer, bytes);
}

extern "C" void recomp_audio_output_reset_voice(uint32_t slot)
{
    if (!recomp_audio_output_on_owner_thread()) return;
    std::lock_guard<std::mutex> lock(audio_mutex);
    if (slot < kVoiceCount) {
        if (voices[slot].stream) ++voice_resets;
        destroyVoice(voices[slot]);
        routing[slot] = {};
    }
}

extern "C" int recomp_audio_output_set_reverb(const RecompAudioReverb *parameters)
{
    if (!recomp_audio_output_on_owner_thread() || !parameters) return 0;
    const RecompAudioReverb &p = *parameters;
    if (!recomp_audio_reverb_valid(p)) return 0;
    std::lock_guard<std::mutex> lock(audio_mutex);
    initializeLocked();
    if (muted.load(std::memory_order_relaxed)) return 1;
    const bool already_open = reverb_device != 0;
    if (audio_device.load(std::memory_order_relaxed) == 0 || !openReverbDevice(p)) return 0;
    if (already_open) {
        std::lock_guard<std::mutex> param_lock(reverb_param_mutex);
        pending_reverb = p;
        reverb_dirty.store(true, std::memory_order_release);
    }
    reverb_ready = true;
    ++reverb_updates;
    return 1;
}

extern "C" int recomp_audio_output_set_voice_routing(uint32_t slot, uint32_t channels,
    const float *dry, const float *wet)
{
    if (!recomp_audio_output_on_owner_thread() || slot >= kVoiceCount ||
        (channels < 1 || channels > 3) || !dry || !wet) return 0;
    std::lock_guard<std::mutex> lock(audio_mutex);
    const uint32_t speakers = recomp_audio_output_speakers();
    VoiceRouting route{};
    route.channels = channels;
    bool wet_send = false;
    for (uint32_t i = 0; i < channels * speakers; ++i) {
        if (!recomp_audio_in_range(dry[i], -kMaxVolumeLevel, kMaxVolumeLevel)) return 0;
        route.dry[i] = dry[i];
    }
    for (uint32_t i = 0; i < channels * 2; ++i) {
        if (!recomp_audio_in_range(wet[i], -kMaxVolumeLevel, kMaxVolumeLevel)) return 0;
        route.wet[i] = wet[i];
        wet_send |= wet[i] != 0.0f;
    }
    initializeLocked();
    if (muted.load(std::memory_order_relaxed)) return 1;
    if (audio_device.load(std::memory_order_relaxed) == 0 || (wet_send && !reverb_ready)) return 0;
    SdlVoice &voice = voices[slot];
    /* A suppressed replay can reuse this slot before its next audio arrives;
       keep the route and let the submit replace the old stream. */
    if (voice.stream && voice.channels != channels) {
        routing[slot] = route;
        ++routing_updates;
        return 1;
    }
    if (std::memcmp(&routing[slot], &route, sizeof route) == 0) return 1;
    routing[slot] = route;
    ++routing_updates;
    return 1;
}

extern "C" void recomp_audio_output_submit(
    uint32_t slot, const uint8_t *pcm, uint32_t bytes,
    uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample,
    int32_t volume_hundredth_db)
{
    std::lock_guard<std::mutex> lock(audio_mutex);
    initializeLocked();
    const SDL_AudioDeviceID dev = audio_device.load(std::memory_order_relaxed);
    if (dev == 0 || bytes == 0) return;
    if (slot >= kVoiceCount || !pcm || bytes > kMaxBufferBytes ||
        sample_rate < kMinSampleRate || sample_rate > kMaxSampleRate ||
        (channels < 1 || channels > 3) ||
        (bits_per_sample != 8 && bits_per_sample != 16 && bits_per_sample != 32)) {
        dropBuffer(slot, "invalid-pcm");
        return;
    }
    const uint32_t block_align = channels * (bits_per_sample / 8);
    if (bytes % block_align != 0) {
        dropBuffer(slot, "partial-frame");
        return;
    }

    SdlVoice &voice = voices[slot];
    const uint32_t speakers = recomp_audio_output_speakers();
    if (routing[slot].channels && routing[slot].channels != channels) {
        dropBuffer(slot, "routing-channel-mismatch");
        return;
    }
    const VoiceRouting route = routing[slot].channels ? routing[slot] : defaultRouting(channels, speakers);
    bool wet_send = false;
    for (uint32_t i = 0; i < channels * 2u; ++i) wet_send |= route.wet[i] != 0.0f;
    if (voice.stream && (voice.sample_rate != sample_rate || voice.channels != channels ||
        (voice.wet_stream != nullptr) != (wet_send && reverb_device != 0))) {
        destroyVoice(voice);
    }
    if (!voice.stream) {
        /* A voice arrives as the float its dry matrix produces (32-bit input
           is IEEE float, 1.0 full scale: the HRTF mix); the wet stream stays
           stereo because the reverb device is. */
        voice.stream = openStream(dev, SDL_AUDIO_F32, speakers, sample_rate);
        if (!voice.stream) {
            dropBuffer(slot, "create-stream");
            return;
        }
        if (wet_send && reverb_device != 0) {
            voice.wet_stream = openStream(reverb_device, SDL_AUDIO_F32, 2u, sample_rate);
            if (!voice.wet_stream) {
                dropBuffer(slot, "create-wet-stream");
                destroyVoice(voice);
                return;
            }
        }
        voice.sample_rate = sample_rate;
        voice.channels = channels;
        voice.ratio = 1.0f;
        voice.level_ms = kPrerollMs;
    }

    const float gain = recomp_audio_db_to_gain(volume_hundredth_db);
    const uint32_t frames = bytes / block_align;
    const uint32_t stream_align = speakers * 4u;
    const int queued = SDL_GetAudioStreamQueued(voice.stream);
    const bool starved = queued <= 0;
    if (starved && voice.bytes_submitted > 0) {
        ++underruns;
        // Rate-limited like dropBuffer so an underrun storm does not stall the 5 ms pump.
        if (underruns <= 8 || (underruns & (underruns - 1)) == 0)
            std::fprintf(stderr, "[audio-output] underrun=%llu slot=%u\n", underruns, slot);
    }
    float queued_ms = queued > 0 ?
        static_cast<float>(queued / stream_align) * 1000.0f / sample_rate : 0.0f;
    if (queued_ms > kMaxQueueMs) {
        dropBuffer(slot, "too-far-ahead");
        return;
    }
    if (starved) {
        if (!putSilence(voice, slot, sample_rate * kPrerollMs / 1000u, speakers)) return;
        queued_ms = static_cast<float>(kPrerollMs);
        voice.level_ms = queued_ms;
    }
    const float ratio = recomp_audio_rate_trim(voice.level_ms, queued_ms, kPrerollMs, kRateTrim);
    if (std::fabs(ratio - voice.ratio) >= 0.0005f) {
        voice.ratio = ratio;
        SDL_SetAudioStreamFrequencyRatio(voice.stream, ratio);
        if (voice.wet_stream) SDL_SetAudioStreamFrequencyRatio(voice.wet_stream, ratio);
    }
    float dry[RecompMatrixRamp::kEntries] = {}, wet[RecompMatrixRamp::kEntries] = {};
    for (uint32_t i = 0; i < channels * speakers; ++i) dry[i] = route.dry[i] * gain;
    for (uint32_t i = 0; i < channels * 2u; ++i) wet[i] = route.wet[i] * gain;
    const uint32_t quantum = sample_rate / 100u;  // XAudio2's 10 ms
    voice.dry.retarget(dry, quantum);
    voice.wet.retarget(wet, quantum);

    float src_chunk[kMixChunkFrames * 3], dry_chunk[kMixChunkFrames * 6], wet_chunk[kMixChunkFrames * 2];
    for (uint32_t done = 0u; done < frames;) {
        const uint32_t chunk = std::min(frames - done, kMixChunkFrames);
        decodeChunk(pcm + static_cast<size_t>(done) * block_align, chunk * channels, bits_per_sample, src_chunk);
        mixChunk(src_chunk, chunk, channels, voice.dry, speakers, dry_chunk);
        if (voice.wet_stream) mixChunk(src_chunk, chunk, channels, voice.wet, 2u, wet_chunk);
        voice.dry.advance(chunk);
        voice.wet.advance(chunk);
        if (!putData(voice, slot, dry_chunk, chunk * speakers * 4u, wet_chunk, chunk * 2u * 4u)) {
            if (done > 0u) {
                SDL_ClearAudioStream(voice.stream);
                if (voice.wet_stream) SDL_ClearAudioStream(voice.wet_stream);
                voice.level_ms = 0.0f;
            }
            return;
        }
        done += chunk;
    }

    ++submitted_buffers;
    submitted_bytes += bytes;
    const bool nonzero = recomp_audio_has_nonzero(pcm, bytes, bits_per_sample);
    if (nonzero) ++nonzero_buffers;
    if (submitted_buffers == 1 || (nonzero && !reported_nonzero[slot])) {
        std::fprintf(stderr,
            "[audio-output] submitted slot=%u bytes=%u rate=%u channels=%u "
            "bits=%u nonzero=%u gain=%.6f\n",
            slot, bytes, sample_rate, channels, bits_per_sample,
            nonzero ? 1u : 0u, static_cast<double>(gain));
    }
    if (nonzero) reported_nonzero[slot] = true;
}
