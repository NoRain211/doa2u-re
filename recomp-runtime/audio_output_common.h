/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared validation, gain, rate-trim and PCM-activity helpers for the XAudio2
   and SDL3 host audio backends. Uses only the C++ standard library symbols
   forwarded by audio_output_xaudio2_test.cpp's test_std shim. */
#ifndef DOA2U_RECOMP_AUDIO_OUTPUT_COMMON_H
#define DOA2U_RECOMP_AUDIO_OUTPUT_COMMON_H

#include "audio_output.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

inline bool recomp_audio_in_range(float value, float low, float high)
{
    return std::isfinite(value) && value >= low && value <= high;
}

inline bool recomp_audio_reverb_valid(const RecompAudioReverb &p)
{
    return p.room >= -10000 && p.room <= 0 &&
        p.room_hf >= -10000 && p.room_hf <= 0 &&
        recomp_audio_in_range(p.room_rolloff, 0.0f, 10.0f) &&
        recomp_audio_in_range(p.decay_time, 0.1f, 20.0f) &&
        recomp_audio_in_range(p.decay_hf_ratio, 0.1f, 2.0f) &&
        p.reflections >= -10000 && p.reflections <= 1000 &&
        recomp_audio_in_range(p.reflections_delay, 0.0f, 0.3f) &&
        p.reverb >= -10000 && p.reverb <= 2000 &&
        recomp_audio_in_range(p.reverb_delay, 0.0f, 0.1f) &&
        recomp_audio_in_range(p.diffusion, 0.0f, 100.0f) &&
        recomp_audio_in_range(p.density, 0.0f, 100.0f) &&
        recomp_audio_in_range(p.hf_reference, 20.0f, 20000.0f);
}

/* Parses RECOMP_AUDIO_GAIN (expected 0..1). Returns 1 for audible gain, 0 for
   explicit mute (0.0), or -1 on invalid input (already logged). */
inline int recomp_audio_parse_gain(const char *setting, double *gain_out)
{
    double gain = 1.0;
    if (setting) {
        char *end = nullptr;
        gain = std::strtod(setting, &end);
        if (end == setting || *end != '\0' || !std::isfinite(gain) ||
            gain < 0.0 || gain > 1.0) {
            std::fprintf(stderr,
                "[audio-output] muted invalid RECOMP_AUDIO_GAIN (expected 0..1)\n");
            return -1;
        }
    }
    *gain_out = gain;
    if (gain == 0.0) {
        std::fprintf(stderr, "[audio-output] muted RECOMP_AUDIO_GAIN=0\n");
        return 0;
    }
    return 1;
}

inline int32_t recomp_audio_clamp_volume_db(int32_t volume_hundredth_db)
{
    if (volume_hundredth_db < -10000) return -10000;
    if (volume_hundredth_db > 0) return 0;
    return volume_hundredth_db;
}

inline float recomp_audio_db_to_gain(int32_t volume_hundredth_db)
{
    volume_hundredth_db = recomp_audio_clamp_volume_db(volume_hundredth_db);
    if (volume_hundredth_db == -10000) return 0.0f;
    if (volume_hundredth_db == 0) return 1.0f;
    return std::pow(10.0f, volume_hundredth_db / 2000.0f);
}

inline float recomp_audio_rate_trim(float &level_ms, float queued_ms,
    uint32_t preroll_ms, float max_trim)
{
    level_ms += (queued_ms - level_ms) / 16.0f; /* smooths pump jitter */
    float ratio = 1.0f + (level_ms - static_cast<float>(preroll_ms)) / 10000.0f;
    if (ratio < 1.0f - max_trim) ratio = 1.0f - max_trim;
    if (ratio > 1.0f + max_trim) ratio = 1.0f + max_trim;
    return ratio;
}

inline bool recomp_audio_has_nonzero(const uint8_t *pcm, uint32_t bytes,
    uint32_t bits_per_sample)
{
    if (bits_per_sample == 32) {
        for (uint32_t i = 0; i + sizeof(uint32_t) <= bytes; i += sizeof(uint32_t)) {
            uint32_t bits;
            std::memcpy(&bits, pcm + i, sizeof bits);
            /* Preserves IEEE-754 signed-zero (-0.0f) silence semantics. */
            if ((bits & 0x7fffffffu) != 0u) return true;
        }
        return false;
    }
    const uint8_t silence = bits_per_sample == 8 ? 0x80u : 0u;
    const uint64_t silent_word = bits_per_sample == 8
        ? UINT64_C(0x8080808080808080) : UINT64_C(0);
    uint32_t i = 0;
    for (; i + sizeof(uint64_t) <= bytes; i += sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, pcm + i, sizeof word);
        if (word != silent_word) return true;
    }
    for (; i < bytes; ++i) {
        if (pcm[i] != silence) return true;
    }
    return false;
}

#endif
