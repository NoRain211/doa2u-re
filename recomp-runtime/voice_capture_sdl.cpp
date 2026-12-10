// SPDX-License-Identifier: GPL-3.0-or-later
#include "voice_capture.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

/* One SDL recording stream on the chosen device. The guest's XVoice mic and
   the host's Opus voice each open their own, in their own format; SDL shares
   the physical device between them. While muted the device stays closed (a
   paused SDL stream keeps it open, which drops Bluetooth headsets to their
   hands-free profile); unmuting opens every wanted stream with its spec. */
struct CaptureStream {
    SDL_AudioStream *stream;
    bool sdl_audio_inited;
    bool wanted;
    SDL_AudioSpec spec;
};

std::mutex capture_mutex;
CaptureStream guest_capture;
CaptureStream host_capture;
bool failure_logged;
bool device_logged;
std::atomic<bool> capture_muted{true};
std::atomic<bool> chat_off{false};
RecompVoiceCaptureSource custom_source;

void releaseLocked(CaptureStream &capture)
{
    if (capture.stream != nullptr) {
        SDL_DestroyAudioStream(capture.stream);
        capture.stream = nullptr;
    }
    if (capture.sdl_audio_inited) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        capture.sdl_audio_inited = false;
    }
}

void closeLocked(CaptureStream &capture)
{
    releaseLocked(capture);
    capture.wanted = false;
}

/* RECOMP_VOICE_MIC names the device: its exact name, else the first whose name
   contains it (both ignoring case); the default device when unset or absent. */
SDL_AudioDeviceID recordingDevice()
{
    const char *wanted = std::getenv("RECOMP_VOICE_MIC");
    if (wanted == nullptr || wanted[0] == '\0') return SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
    int count = 0;
    SDL_AudioDeviceID *devices = SDL_GetAudioRecordingDevices(&count);
    SDL_AudioDeviceID exact = 0, partial = 0;
    for (int i = 0; devices != nullptr && i < count && exact == 0; ++i) {
        const char *name = SDL_GetAudioDeviceName(devices[i]);
        if (name == nullptr) continue;
        if (SDL_strcasecmp(name, wanted) == 0) exact = devices[i];
        else if (partial == 0 && SDL_strcasestr(name, wanted) != nullptr) partial = devices[i];
    }
    SDL_free(devices);
    const SDL_AudioDeviceID found = exact != 0 ? exact : partial;
    if (!device_logged) {
        device_logged = true;
        if (found != 0) std::fprintf(stderr, "recomp voice: RECOMP_VOICE_MIC uses %s\n", SDL_GetAudioDeviceName(found));
        else std::fprintf(stderr, "recomp voice: no microphone matches RECOMP_VOICE_MIC; using the default\n");
    }
    return found != 0 ? found : SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
}

bool startLocked(CaptureStream &capture)
{
    const SDL_AudioSpec &desired = capture.spec;
    releaseLocked(capture);
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        if (!failure_logged) {
            std::fprintf(stderr, "recomp voice: SDL audio init failed: %s\n", SDL_GetError());
            failure_logged = true;
        }
        return false;
    }
    capture.sdl_audio_inited = true;
    capture.stream = SDL_OpenAudioDeviceStream(recordingDevice(), &desired, nullptr, nullptr);
    if (capture.stream == nullptr) {
        if (!failure_logged) {
            std::fprintf(stderr, "recomp voice: no microphone available (%s); listening only\n", SDL_GetError());
            failure_logged = true;
        }
        releaseLocked(capture);
        return false;
    }
    if (!SDL_ResumeAudioStreamDevice(capture.stream)) {
        std::fprintf(stderr, "recomp voice: failed to start microphone (%s)\n", SDL_GetError());
        releaseLocked(capture);
        return false;
    }
    failure_logged = false;
    std::fprintf(stderr, "recomp voice: microphone opened (%d Hz, %d ch, %s)\n", desired.freq, desired.channels,
        desired.format == SDL_AUDIO_S16 ? "16-bit" : "8-bit");
    return true;
}

/* A muted stream opens its device on unmute. */
bool openLocked(CaptureStream &capture, const SDL_AudioSpec &desired)
{
    closeLocked(capture);
    capture.spec = desired;
    capture.wanted = true;
    if (capture_muted.load(std::memory_order_relaxed)) return true;
    capture.wanted = startLocked(capture);
    return capture.wanted;
}

/* Drops a stale backlog past max_backlog bytes down to keep bytes, so voice
   stays low-latency after a hitch. */
void trimBacklogLocked(SDL_AudioStream *stream, int available, int max_backlog, int keep)
{
    if (available <= max_backlog) return;
    int drop = available - keep;
    uint8_t scratch[1920];
    while (drop > 0) {
        const int chunk = drop < static_cast<int>(sizeof scratch) ? drop : static_cast<int>(sizeof scratch);
        const int got = SDL_GetAudioStreamData(stream, scratch, chunk);
        if (got <= 0) break;
        drop -= got;
    }
}

}  // namespace

/* RECOMP_VOICE's forced Voice Chat choice, or -1 when unset. */
static int voiceEnvChoice()
{
    static const int choice = []() {
        const char *env = std::getenv("RECOMP_VOICE");
        if (env != nullptr && std::strcmp(env, "0") == 0) return static_cast<int>(RECOMP_VOICE_CHAT_OFF);
        if (env != nullptr && std::strcmp(env, "1") == 0) return static_cast<int>(RECOMP_VOICE_CHAT_ON);
        return -1;
    }();
    return choice;
}

void recomp_voice_capture_set_chat(unsigned choice)
{
    const int forced = voiceEnvChoice();
    if (forced >= 0) choice = static_cast<unsigned>(forced);
    chat_off.store(choice == RECOMP_VOICE_CHAT_OFF, std::memory_order_relaxed);
    recomp_voice_capture_set_muted(choice != RECOMP_VOICE_CHAT_ON);
    std::fprintf(stderr, "recomp voice: voice chat %s\n", choice == RECOMP_VOICE_CHAT_OFF ? "off"
        : recomp_voice_capture_muted() ? "on, microphone muted (F7 unmutes)" : "on, microphone live");
}

bool recomp_voice_capture_enabled(void)
{
    return voiceEnvChoice() != RECOMP_VOICE_CHAT_OFF && !chat_off.load(std::memory_order_relaxed);
}

bool recomp_voice_capture_open(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (!recomp_voice_capture_enabled()) return false;
    if (custom_source != nullptr) return true;
    closeLocked(guest_capture);
    if (sample_rate == 0u || channels == 0u || (bits_per_sample != 16u && bits_per_sample != 8u)) return false;
    SDL_AudioSpec desired{};
    desired.format = bits_per_sample == 16u ? SDL_AUDIO_S16 : SDL_AUDIO_U8;
    desired.channels = static_cast<int>(channels);
    desired.freq = static_cast<int>(sample_rate);
    return openLocked(guest_capture, desired);
}

void recomp_voice_capture_close(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    closeLocked(guest_capture);
}

uint32_t recomp_voice_capture_read(uint8_t *out, uint32_t bytes)
{
    if (out == nullptr || bytes == 0u) return 0u;
    std::memset(out, 0, bytes);
    if (!recomp_voice_capture_enabled()) return 0u;

    std::lock_guard<std::mutex> lock(capture_mutex);
    SDL_AudioStream *stream = guest_capture.stream;
    if (capture_muted.load(std::memory_order_relaxed)) {
        if (stream != nullptr) SDL_ClearAudioStream(stream);
        return 0u;
    }
    if (custom_source != nullptr) {
        const uint32_t got = custom_source(out, bytes);
        return got < bytes ? got : bytes;
    }
    if (stream == nullptr) return 0u;
    const int available = SDL_GetAudioStreamAvailable(stream);
    if (available <= 0) return 0u;
    trimBacklogLocked(stream, available, static_cast<int>(bytes * 6u), static_cast<int>(bytes * 2u));
    const int got = SDL_GetAudioStreamData(stream, out, static_cast<int>(bytes));
    return got > 0 ? static_cast<uint32_t>(got) : 0u;
}

void recomp_voice_capture_trim(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (guest_capture.stream != nullptr && SDL_GetAudioStreamAvailable(guest_capture.stream) > 0)
        SDL_ClearAudioStream(guest_capture.stream);
}

bool recomp_voice_capture_host_open(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    if (!recomp_voice_capture_enabled()) return false;
    SDL_AudioSpec desired{};
    desired.format = SDL_AUDIO_S16;
    desired.channels = 1;
    desired.freq = RECOMP_VOICE_CAPTURE_HOST_RATE;
    return openLocked(host_capture, desired);
}

void recomp_voice_capture_host_close(void)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    closeLocked(host_capture);
}

uint32_t recomp_voice_capture_host_read(int16_t *out, uint32_t samples)
{
    if (out == nullptr || samples == 0u) return 0u;
    std::lock_guard<std::mutex> lock(capture_mutex);
    SDL_AudioStream *stream = host_capture.stream;
    if (stream == nullptr) return 0u;
    if (capture_muted.load(std::memory_order_relaxed)) {
        SDL_ClearAudioStream(stream);
        return 0u;
    }
    const int bytes = static_cast<int>(samples * sizeof *out);
    const int available = SDL_GetAudioStreamAvailable(stream);
    if (available < bytes) return 0u;
    trimBacklogLocked(stream, available, bytes * 6, bytes * 2);
    return SDL_GetAudioStreamData(stream, out, bytes) == bytes ? samples : 0u;
}

void recomp_voice_capture_set_muted(bool muted)
{
    std::lock_guard<std::mutex> lock(capture_mutex);
    CaptureStream *streams[2] = {&guest_capture, &host_capture};
    if (muted) {
        capture_muted.store(true, std::memory_order_relaxed);
        for (CaptureStream *capture : streams) releaseLocked(*capture);
        return;
    }
    if (!capture_muted.load(std::memory_order_relaxed)) return;
    for (CaptureStream *capture : streams) {
        if (!capture->wanted || startLocked(*capture)) continue;
        std::fprintf(stderr, "recomp voice: failed to open microphone; staying muted\n");
        for (CaptureStream *opened : streams) releaseLocked(*opened);
        return;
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
