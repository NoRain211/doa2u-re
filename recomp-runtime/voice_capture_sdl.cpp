// SPDX-License-Identifier: GPL-3.0-or-later
#include "voice_capture.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

std::mutex capture_mutex;
SDL_AudioStream *capture_stream;
bool sdl_audio_inited;
bool failure_logged;
std::atomic<bool> capture_muted{false};
RecompVoiceCaptureSource custom_source;

void closeLocked()
{
    if (capture_stream != nullptr) {
        SDL_DestroyAudioStream(capture_stream);
        capture_stream = nullptr;
    }
    if (sdl_audio_inited) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        sdl_audio_inited = false;
    }
}

}  // namespace

bool recomp_voice_capture_enabled(void)
{
    static const bool enabled = []() {
        const char *env = std::getenv("RECOMP_VOICE");
        return env == nullptr || std::strcmp(env, "0") != 0;
    }();
    return enabled;
}

bool recomp_voice_capture_open(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (!recomp_voice_capture_enabled()) return false;
    if (custom_source != nullptr) return true;
    closeLocked();
    if (sample_rate == 0u || channels == 0u || (bits_per_sample != 16u && bits_per_sample != 8u)) return false;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        if (!failure_logged) {
            std::fprintf(stderr, "recomp voice: SDL audio init failed: %s\n", SDL_GetError());
            failure_logged = true;
        }
        return false;
    }
    sdl_audio_inited = true;

    SDL_AudioSpec desired{};
    desired.format = bits_per_sample == 16u ? SDL_AUDIO_S16 : SDL_AUDIO_U8;
    desired.channels = static_cast<int>(channels);
    desired.freq = static_cast<int>(sample_rate);
    capture_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &desired, nullptr, nullptr);
    if (capture_stream == nullptr) {
        if (!failure_logged) {
            std::fprintf(stderr, "recomp voice: no microphone available (%s); listening only\n", SDL_GetError());
            failure_logged = true;
        }
        closeLocked();
        return false;
    }
    if (!capture_muted.load(std::memory_order_relaxed) && !SDL_ResumeAudioStreamDevice(capture_stream)) {
        std::fprintf(stderr, "recomp voice: failed to start microphone (%s)\n", SDL_GetError());
        closeLocked();
        return false;
    }
    failure_logged = false;
    std::fprintf(stderr, "recomp voice: microphone opened (%u Hz, %u ch, %u-bit)\n",
        sample_rate, channels, bits_per_sample);
    return true;
}

void recomp_voice_capture_close(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    closeLocked();
}

uint32_t recomp_voice_capture_read(uint8_t *out, uint32_t bytes)
{
    if (out == nullptr || bytes == 0u) return 0u;
    std::memset(out, 0, bytes);
    if (!recomp_voice_capture_enabled()) return 0u;

    std::lock_guard<std::mutex> lock(capture_mutex);
    if (capture_muted.load(std::memory_order_relaxed)) {
        if (capture_stream != nullptr) SDL_ClearAudioStream(capture_stream);
        return 0u;
    }
    if (custom_source != nullptr) {
        const uint32_t got = custom_source(out, bytes);
        return got < bytes ? got : bytes;
    }
    if (capture_stream == nullptr) return 0u;
    const int available = SDL_GetAudioStreamAvailable(capture_stream);
    if (available <= 0) return 0u;
    /* Trim stale backlog past ~120 ms so voice stays low-latency after a hitch. */
    const int max_backlog = static_cast<int>(bytes * 6u);
    if (available > max_backlog) {
        int drop = available - static_cast<int>(bytes * 2u);
        uint8_t scratch[640];
        while (drop > 0) {
            const int chunk = drop < static_cast<int>(sizeof scratch) ? drop : static_cast<int>(sizeof scratch);
            const int got = SDL_GetAudioStreamData(capture_stream, scratch, chunk);
            if (got <= 0) break;
            drop -= got;
        }
    }
    const int got = SDL_GetAudioStreamData(capture_stream, out, static_cast<int>(bytes));
    return got > 0 ? static_cast<uint32_t>(got) : 0u;
}

void recomp_voice_capture_trim(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (capture_stream != nullptr && SDL_GetAudioStreamAvailable(capture_stream) > 0)
        SDL_ClearAudioStream(capture_stream);
}

void recomp_voice_capture_set_muted(bool muted)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (muted) {
        capture_muted.store(true, std::memory_order_relaxed);
        if (capture_stream != nullptr) {
            SDL_PauseAudioStreamDevice(capture_stream);
            SDL_ClearAudioStream(capture_stream);
        }
        return;
    }
    if (capture_stream != nullptr) {
        SDL_ClearAudioStream(capture_stream);
        if (!SDL_ResumeAudioStreamDevice(capture_stream)) {
            std::fprintf(stderr, "recomp voice: failed to resume microphone (%s); staying muted\n", SDL_GetError());
            capture_muted.store(true, std::memory_order_relaxed);
            return;
        }
    }
    capture_muted.store(false, std::memory_order_relaxed);
}

bool recomp_voice_capture_muted(void)
{
    return capture_muted.load(std::memory_order_relaxed);
}

void recomp_voice_capture_set_source(RecompVoiceCaptureSource source)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    custom_source = source;
}
