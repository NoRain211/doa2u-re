/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Voice Mask (voice_mask_dsp.h). Each hop analyses the last N input
   samples: the windowed spectrum gives the spectral envelope (the formants,
   a power average over about one harmonic spacing either side) and the
   input's normalized cross-correlation the pitch and voicing. The source, a
   zero-mean band-wide pulse train at the mask's f0 mixed with noise by
   voicing, is kept as its own running signal so the overlapping frames agree;
   each frame whitens its spectrum and lays the warped envelope over it, then
   overlap-adds the result. */
#include "voice_mask_dsp.h"

#include <math.h>
#include <string.h>

enum {
    N = RECOMP_VOICE_MASK_N,
    HOP = RECOMP_VOICE_MASK_HOP,
    BINS = RECOMP_VOICE_MASK_BINS,
    MIN_LAG = RECOMP_VOICE_MASK_RATE / 1000, /* 1000 Hz */
    MAX_LAG = RECOMP_VOICE_MASK_RATE / 75,   /* 75 Hz: the correlation window gets too short below */
    MAX_RADIUS = 24,
};

#define RATE ((float)RECOMP_VOICE_MASK_RATE)
#define BIN_HZ (RATE / (float)N)
#define F0_MIN 50.0f
#define F0_MAX 1000.0f
/* Hann analysis and synthesis at a quarter-window hop sum to 1.5. */
#define WOLA_GAIN (1.0f / 1.5f)
/* About -70 dBFS: quieter frames carry no pitch. */
#define SILENT_ENERGY (1e-7 * (double)N)

typedef struct Complex {
    float re, im;
} Complex;

static bool tables_ready;
static float hann[N];
static float twiddle_cos[N / 2], twiddle_sin[N / 2];

static void init_tables(void)
{
    if (tables_ready) return;
    const double two_pi = 6.283185307179586;
    for (unsigned n = 0u; n < N; ++n) hann[n] = (float)(0.5 - 0.5 * cos(two_pi * n / (double)N));
    for (unsigned k = 0u; k < N / 2; ++k) {
        twiddle_cos[k] = (float)cos(two_pi * k / (double)N);
        twiddle_sin[k] = (float)sin(two_pi * k / (double)N);
    }
    tables_ready = true;
}

/* In-place radix-2 FFT; the inverse scales by 1 / N. */
static void fft(Complex *a, bool inverse)
{
    for (unsigned i = 1u, j = 0u; i < N; ++i) {
        unsigned bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j |= bit;
        if (i < j) {
            const Complex t = a[i];
            a[i] = a[j];
            a[j] = t;
        }
    }
    for (unsigned len = 2u; len <= N; len <<= 1) {
        const unsigned half = len / 2u, step = N / len;
        for (unsigned i = 0u; i < N; i += len) {
            for (unsigned k = 0u; k < half; ++k) {
                const float wr = twiddle_cos[k * step];
                const float wi = inverse ? twiddle_sin[k * step] : -twiddle_sin[k * step];
                const Complex u = a[i + k], v = a[i + k + half];
                const Complex t = {v.re * wr - v.im * wi, v.re * wi + v.im * wr};
                a[i + k] = (Complex){u.re + t.re, u.im + t.im};
                a[i + k + half] = (Complex){u.re - t.re, u.im - t.im};
            }
        }
    }
    if (inverse)
        for (unsigned i = 0u; i < N; ++i) a[i].re /= (float)N, a[i].im /= (float)N;
}

static float clampf(float value, float low, float high)
{
    return value < low ? low : value > high ? high : value;
}

RecompVoiceMaskParams recomp_voice_mask_params(const RecompVoiceMask *mask)
{
    RecompVoiceMaskParams params = {false, 1.0f, 1.0f, 0.0f, 1.0f};
    if (mask == NULL) return params;
    /* x >= 0 is false for NaN, which counts as unused like the game's -1. */
    params.active = mask->spec >= 0.0f || mask->pitch >= 0.0f || mask->whisper >= 0.0f || mask->robot >= 0.0f;
    if (mask->spec >= 0.0f) params.warp = clampf(0.65f + 0.85f * mask->spec, 0.65f, 1.5f);
    if (mask->whisper >= 0.0f) params.voicing = clampf(mask->whisper, 0.0f, 1.0f);
    else if (mask->robot >= 0.0f) params.robot_hz = clampf(50.0f + 450.0f * mask->robot, 50.0f, 500.0f);
    else if (mask->pitch >= 0.0f) params.ratio = clampf(0.5f + 3.0f * mask->pitch, 0.5f, 3.5f);
    return params;
}

void recomp_voice_mask_reset(RecompVoiceMaskDsp *dsp)
{
    memset(dsp, 0, sizeof *dsp);
    dsp->last_f0 = 120.0f;
    dsp->noise = 0x9e3779b9u;
}

/* env[k] = sqrt(mean of power over k - radius .. k + radius). */
static void smooth_envelope(const float *power, float *env, int radius)
{
    double prefix[BINS + 1];
    prefix[0] = 0.0;
    for (int k = 0; k < BINS; ++k) prefix[k + 1] = prefix[k] + power[k];
    for (int k = 0; k < BINS; ++k) {
        const int low = k - radius < 0 ? 0 : k - radius;
        const int high = k + radius >= BINS ? BINS - 1 : k + radius;
        const double mean = (prefix[high + 1] - prefix[low]) / (high - low + 1);
        env[k] = mean > 0.0 ? (float)sqrt(mean) : 0.0f;
    }
}

static int spacing_radius(float f0)
{
    const int radius = (int)ceilf(f0 / BIN_HZ);
    return radius < 2 ? 2 : radius > MAX_RADIUS ? MAX_RADIUS : radius;
}

/* Pitch and voicing from the input's normalized cross-correlation between its
   oldest W samples and each lag: the first peak within 90% of the strongest.
   Noise scores about 1 / sqrt(W), well under speech's voicing. */
static void estimate_pitch(const float *x, double energy, float *f0, float *voicing)
{
    enum { W = N - MAX_LAG - 2 };
    *voicing = 0.0f;
    if (energy < SILENT_ENERGY) return;
    double head = 0.0, tail = 0.0;
    for (unsigned n = 0u; n < W; ++n) {
        head += (double)x[n] * x[n];
        tail += (double)x[MIN_LAG - 1 + n] * x[MIN_LAG - 1 + n];
    }
    float norm[MAX_LAG + 2];
    float best = 0.0f;
    for (unsigned lag = MIN_LAG - 1; lag <= MAX_LAG + 1; ++lag) {
        float sum = 0.0f;
        for (unsigned n = 0u; n < W; ++n) sum += x[n] * x[n + lag];
        norm[lag] = head > 0.0 && tail > 0.0 ? (float)(sum / sqrt(head * tail)) : 0.0f;
        if (lag >= MIN_LAG && lag <= MAX_LAG && norm[lag] > best) best = norm[lag];
        tail += (double)x[lag + W] * x[lag + W] - (double)x[lag] * x[lag]; /* slide to lag + 1 */
    }
    if (!(best > 0.0f)) return;
    for (unsigned lag = MIN_LAG; lag <= MAX_LAG; ++lag) {
        if (norm[lag] < 0.9f * best || norm[lag] < norm[lag - 1] || norm[lag] < norm[lag + 1]) continue;
        const float left = norm[lag - 1], mid = norm[lag], right = norm[lag + 1];
        const float bend = left - 2.0f * mid + right;
        const float offset = bend < 0.0f ? clampf(0.5f * (left - right) / bend, -0.5f, 0.5f) : 0.0f;
        *voicing = clampf(mid, 0.0f, 1.0f);
        *f0 = RATE / ((float)lag + offset);
        return;
    }
}

static float next_noise(RecompVoiceMaskDsp *dsp)
{
    uint32_t x = dsp->noise;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    dsp->noise = x;
    /* Uniform in -sqrt(3)..sqrt(3): unit power. */
    return ((float)(x >> 8) / 8388608.0f - 1.0f) * 1.7320508f;
}

/* The source's next HOP samples: unit power, pulses by sqrt(voicing) and
   noise by sqrt(1 - voicing). A pulse between two samples is shared by both. */
static void extend_excitation(RecompVoiceMaskDsp *dsp, float f0, float voicing)
{
    memmove(dsp->excitation, dsp->excitation + HOP, (N - HOP) * sizeof *dsp->excitation);
    float *out = dsp->excitation + N - HOP;
    const double increment = f0 / RATE;
    const float amplitude = sqrtf(RATE / f0);
    const float mean = amplitude * (float)increment; /* the pulses' DC, removed */
    const float pulse_gain = sqrtf(voicing), noise_gain = sqrtf(1.0f - voicing);
    for (unsigned i = 0u; i < HOP; ++i) {
        float pulse = dsp->pulse_carry;
        dsp->pulse_carry = 0.0f;
        dsp->pulse_phase += increment;
        if (dsp->pulse_phase >= 1.0) {
            dsp->pulse_phase -= 1.0;
            const float late = (float)(dsp->pulse_phase / increment);
            pulse += amplitude * (1.0f - late);
            dsp->pulse_carry = amplitude * late;
        }
        out[i] = pulse_gain * (pulse - mean) + noise_gain * next_noise(dsp);
    }
}

static void process_hop(RecompVoiceMaskDsp *dsp, const RecompVoiceMaskParams *params)
{
    Complex frame[N];
    float power[BINS], envelope[BINS], warped[BINS];
    double energy = 0.0;
    for (unsigned n = 0u; n < N; ++n) {
        const float x = dsp->input[n] * hann[n];
        frame[n] = (Complex){x, 0.0f};
        energy += (double)x * x;
    }
    fft(frame, false);
    for (unsigned k = 0u; k < BINS; ++k) power[k] = frame[k].re * frame[k].re + frame[k].im * frame[k].im;

    float f0 = dsp->last_f0, voicing = 0.0f;
    estimate_pitch(dsp->input, energy, &f0, &voicing);
    if (voicing > 0.3f) dsp->last_f0 = f0;
    /* Speech's periodicity runs about 0.3 (noise) to 0.8 (a held vowel). */
    voicing = clampf((voicing - 0.3f) / 0.5f, 0.0f, 1.0f) * params->voicing;
    float target = params->robot_hz > 0.0f ? params->robot_hz : dsp->last_f0 * params->ratio;
    target = clampf(target, F0_MIN, F0_MAX);

    smooth_envelope(power, envelope, spacing_radius(dsp->last_f0));
    double source_energy = 0.0, warped_energy = 0.0;
    for (unsigned k = 0u; k < BINS; ++k) {
        unsigned from = (unsigned)((float)k * params->warp);
        if (from > BINS - 1u) from = BINS - 1u;
        warped[k] = envelope[from];
        source_energy += (double)envelope[k] * envelope[k];
        warped_energy += (double)warped[k] * warped[k];
    }
    const float level = warped_energy > 0.0 ? (float)sqrt(source_energy / warped_energy) : 0.0f;

    extend_excitation(dsp, target, voicing);
    for (unsigned n = 0u; n < N; ++n) frame[n] = (Complex){dsp->excitation[n] * hann[n], 0.0f};
    fft(frame, false);
    float source_power[BINS], source_envelope[BINS];
    for (unsigned k = 0u; k < BINS; ++k)
        source_power[k] = frame[k].re * frame[k].re + frame[k].im * frame[k].im;
    smooth_envelope(source_power, source_envelope, spacing_radius(target));
    for (unsigned k = 0u; k < BINS; ++k) {
        const float gain = source_envelope[k] > 1e-9f ? level * warped[k] / source_envelope[k] : 0.0f;
        frame[k].re *= gain;
        frame[k].im *= gain;
    }
    frame[0] = (Complex){0.0f, 0.0f}; /* DC is an offset, not voice */
    frame[N / 2].im = 0.0f;
    for (unsigned k = 1u; k < N / 2; ++k) frame[N - k] = (Complex){frame[k].re, -frame[k].im};
    fft(frame, true);

    for (unsigned n = 0u; n < N; ++n) {
        const float y = frame[n].re * hann[n] * WOLA_GAIN;
        if (isfinite(y)) dsp->overlap[n] += y;
    }
    memcpy(dsp->ready, dsp->overlap, sizeof dsp->ready);
    memmove(dsp->overlap, dsp->overlap + HOP, (N - HOP) * sizeof *dsp->overlap);
    memset(dsp->overlap + N - HOP, 0, HOP * sizeof *dsp->overlap);
}

/* The resynthesized pulses peak about 6 dB higher than speech for the same
   level; above -6 dBFS they bend smoothly towards full scale instead of
   hard-clipping into crackle. */
static float soft_clip(float x)
{
    const float knee = 0.5f, magnitude = fabsf(x);
    if (magnitude <= knee) return x;
    return copysignf(knee + (1.0f - knee) * tanhf((magnitude - knee) / (1.0f - knee)), x);
}

void recomp_voice_mask_process(RecompVoiceMaskDsp *dsp, const RecompVoiceMask *mask, int16_t *pcm, size_t samples)
{
    const RecompVoiceMaskParams params = recomp_voice_mask_params(mask);
    if (!params.active) {
        if (dsp->running) recomp_voice_mask_reset(dsp);
        return;
    }
    init_tables();
    if (!dsp->running) {
        recomp_voice_mask_reset(dsp);
        dsp->running = true;
    }
    for (size_t i = 0u; i < samples; ++i) {
        const float out = dsp->ready[dsp->filled];
        dsp->input[N - HOP + dsp->filled] = (float)pcm[i] / 32768.0f;
        if (++dsp->filled == HOP) {
            process_hop(dsp, &params);
            memmove(dsp->input, dsp->input + HOP, (N - HOP) * sizeof *dsp->input);
            dsp->filled = 0u;
        }
        const float scaled = isfinite(out) ? soft_clip(out) * 32768.0f : 0.0f;
        pcm[i] = (int16_t)lrintf(clampf(scaled, -32768.0f, 32767.0f));
    }
}
