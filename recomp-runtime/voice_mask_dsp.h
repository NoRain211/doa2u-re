/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_VOICE_MASK_DSP_H
#define DOA2U_RECOMP_VOICE_MASK_DSP_H

/* The game's Voice Mask, applied on the host to 48 kHz mono voice before the
   Opus encoder (live_voice.c). The mask is the guest's g_voice_mask
   (0xf24b44..0xf24b50), which voicemail_set_effect (0x2a6b60) fills from the
   nine presets at g_voice_mask_presets (0x4688a0) and voice_set_custom_mask
   (0x2a6a90) from the CUSTOM sliders: each field 0..1, or negative when
   unused. The XHV library's effect maps them as recomp_voice_mask_params
   does (setup 0x2ca290, per-frame pitch and voicing 0x2ca0a0, envelope warp
   0x2c9dc0), and the processor here is a short-time-FFT source-filter vocoder
   that resynthesizes each frame's spectral envelope over a new source:
   N 1024, hop 256, Hann windows. It is a semantic replacement; bit parity
   with the Xbox DSP is not a goal. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RecompVoiceMask {
    float spec;    /* formant shift */
    float pitch;   /* pitch scale */
    float whisper; /* voicing kept; overrides pitch and robot */
    float robot;   /* monotone pitch; overrides pitch */
} RecompVoiceMask;

/* What a mask asks for. active is false only when every field is negative (or
   NaN): the NONE preset, which bypasses the processor. */
typedef struct RecompVoiceMaskParams {
    bool active;
    float warp;     /* envelope bin warp: 0.65 + 0.85 * spec in 0.65..1.5; 1 unused */
    float ratio;    /* f0 scale: 0.5 + 3 * pitch in 0.5..3.5; 1 unused */
    float robot_hz; /* monotone f0: 50 + 450 * robot in 50..500; 0 unused */
    float voicing;  /* voicing scale: whisper in 0..1; 1 unused */
} RecompVoiceMaskParams;

RecompVoiceMaskParams recomp_voice_mask_params(const RecompVoiceMask *mask);

enum {
    RECOMP_VOICE_MASK_RATE = 48000,
    RECOMP_VOICE_MASK_N = 1024,
    RECOMP_VOICE_MASK_HOP = 256,
    RECOMP_VOICE_MASK_BINS = RECOMP_VOICE_MASK_N / 2 + 1,
};

typedef struct RecompVoiceMaskDsp {
    float input[RECOMP_VOICE_MASK_N];      /* the last N input samples */
    float excitation[RECOMP_VOICE_MASK_N]; /* the last N source samples */
    float overlap[RECOMP_VOICE_MASK_N];    /* overlap-add accumulator */
    float ready[RECOMP_VOICE_MASK_HOP];    /* finished output, played as input arrives */
    unsigned filled;                       /* input samples toward the next hop */
    double pulse_phase;                    /* source pulse train phase, 0..1 */
    float pulse_carry;                     /* the part of a pulse that lands on the next sample */
    float last_f0;
    uint32_t noise;
    bool running;
} RecompVoiceMaskDsp;

void recomp_voice_mask_reset(RecompVoiceMaskDsp *dsp);
/* Processes pcm in place, any length. An inactive mask leaves pcm untouched
   with no delay and resets the processor; an active one delays its output by
   N samples (21 ms). */
void recomp_voice_mask_process(RecompVoiceMaskDsp *dsp, const RecompVoiceMask *mask, int16_t *pcm, size_t samples);

#ifdef __cplusplus
}
#endif

#endif
