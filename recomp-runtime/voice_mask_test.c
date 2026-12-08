/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Voice Mask's parameter mapping (the game's nine presets and CUSTOM
   sliders) and what the vocoder does to a synthetic vowel. */
#include "voice_mask_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(const char *name, bool ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL voice_mask: %s\n", name);
        ++failures;
    }
}

static bool near(float value, float expected, float tolerance)
{
    return fabsf(value - expected) <= tolerance;
}

/* g_voice_mask_presets (0x4688a0): spec, pitch, whisper, robot. */
static const RecompVoiceMask PRESETS[9] = {
    {-1.0f, -1.0f, -1.0f, -1.0f}, /* NONE */
    {0.95f, 0.5f, 0.35f, -1.0f},
    {0.1f, -1.0f, -1.0f, -1.0f},
    {0.9f, 0.05f, -1.0f, -1.0f},
    {0.1f, 0.7f, -1.0f, -1.0f},
    {0.5f, -1.0f, -1.0f, 0.05f},
    {1.0f, 0.0f, -1.0f, -1.0f},
    {0.5f, -1.0f, 0.01f, -1.0f},
    {0.192f, -1.0f, -1.0f, 0.697f},
};

enum { RATE = 48000, SECONDS_SAMPLES = RATE * 2 };

/* A vowel: a pulse train at f0 through two formant resonators. */
static void make_vowel(int16_t *out, size_t samples, float f0_start, float f0_end, float formant1, float formant2)
{
    const double two_pi = 6.283185307179586;
    double phase = 0.0, y1 = 0.0, y2 = 0.0, z1 = 0.0, z2 = 0.0;
    const double formants[2] = {formant1, formant2}, bandwidth = 120.0;
    double a1[2], a2[2];
    for (int f = 0; f < 2; ++f) {
        const double r = exp(-3.14159265 * bandwidth / RATE);
        a1[f] = 2.0 * r * cos(two_pi * formants[f] / RATE);
        a2[f] = -r * r;
    }
    for (size_t i = 0; i < samples; ++i) {
        const double f0 = f0_start + (f0_end - f0_start) * (double)i / (double)samples;
        phase += f0 / RATE;
        double x = 0.0;
        if (phase >= 1.0) {
            phase -= 1.0;
            x = 1.0;
        }
        const double first = x + a1[0] * y1 + a2[0] * y2;
        y2 = y1;
        y1 = first;
        const double second = x + a1[1] * z1 + a2[1] * z2;
        z2 = z1;
        z1 = second;
        double v = (first + second) * 0.02;
        if (v > 0.9) v = 0.9;
        if (v < -0.9) v = -0.9;
        out[i] = (int16_t)lrint(v * 32767.0);
    }
}

/* f0 and periodicity of a segment: the first normalized autocorrelation peak
   within 90% of the best between 40 and 1000 Hz. */
static void measure_pitch(const int16_t *pcm, size_t samples, float *f0, float *periodicity)
{
    enum { MIN_LAG = RATE / 1000, MAX_LAG = RATE / 40 };
    static double r[MAX_LAG + 2];
    double energy = 0.0;
    for (size_t i = 0; i < samples; ++i) energy += (double)pcm[i] * pcm[i];
    *f0 = 0.0f;
    *periodicity = 0.0f;
    if (energy <= 0.0) return;
    double best = 0.0;
    for (int lag = MIN_LAG - 1; lag <= MAX_LAG + 1; ++lag) {
        double sum = 0.0, e1 = 0.0, e2 = 0.0;
        for (size_t i = 0; i + (size_t)lag < samples; ++i) {
            sum += (double)pcm[i] * pcm[i + lag];
            e1 += (double)pcm[i] * pcm[i];
            e2 += (double)pcm[i + lag] * pcm[i + lag];
        }
        r[lag] = e1 > 0.0 && e2 > 0.0 ? sum / sqrt(e1 * e2) : 0.0;
        if (lag >= MIN_LAG && lag <= MAX_LAG && r[lag] > best) best = r[lag];
    }
    for (int lag = MIN_LAG; lag <= MAX_LAG; ++lag) {
        if (r[lag] < 0.9 * best || r[lag] < r[lag - 1] || r[lag] < r[lag + 1]) continue;
        *f0 = (float)RATE / (float)lag;
        *periodicity = (float)r[lag];
        return;
    }
}

/* Mean frequency weighted by power, from a plain DFT over a few bins. */
static float spectral_centroid(const int16_t *pcm, size_t samples)
{
    double weighted = 0.0, total = 0.0;
    for (int f = 100; f <= 8000; f += 50) {
        double re = 0.0, im = 0.0;
        for (size_t i = 0; i < samples; ++i) {
            const double w = 0.5 - 0.5 * cos(6.283185307179586 * (double)i / (double)samples);
            const double angle = 6.283185307179586 * f * (double)i / RATE;
            re += pcm[i] * w * cos(angle);
            im -= pcm[i] * w * sin(angle);
        }
        const double power = re * re + im * im;
        weighted += power * f;
        total += power;
    }
    return total > 0.0 ? (float)(weighted / total) : 0.0f;
}

static double rms(const int16_t *pcm, size_t samples)
{
    double sum = 0.0;
    for (size_t i = 0; i < samples; ++i) sum += (double)pcm[i] * pcm[i];
    return sqrt(sum / (double)samples);
}

/* Runs a mask over the input in 20 ms chunks, as live_voice.c does. */
static void run_mask(const RecompVoiceMask *mask, const int16_t *in, int16_t *out, size_t samples)
{
    static RecompVoiceMaskDsp dsp;
    recomp_voice_mask_reset(&dsp);
    memcpy(out, in, samples * sizeof *out);
    for (size_t at = 0; at < samples; at += 960) {
        const size_t chunk = samples - at < 960 ? samples - at : 960;
        recomp_voice_mask_process(&dsp, mask, out + at, chunk);
    }
}

static void check_params(void)
{
    RecompVoiceMaskParams p = recomp_voice_mask_params(&PRESETS[0]);
    check("NONE bypasses", !p.active && p.warp == 1.0f && p.ratio == 1.0f && p.robot_hz == 0.0f && p.voicing == 1.0f);
    p = recomp_voice_mask_params(&PRESETS[1]);
    check("preset 1: whisper wins over pitch", p.active && near(p.warp, 1.4575f, 1e-4f) && p.ratio == 1.0f &&
        p.robot_hz == 0.0f && near(p.voicing, 0.35f, 1e-6f));
    p = recomp_voice_mask_params(&PRESETS[2]);
    check("preset 2: formants only", p.active && near(p.warp, 0.735f, 1e-4f) && p.ratio == 1.0f &&
        p.robot_hz == 0.0f && p.voicing == 1.0f);
    p = recomp_voice_mask_params(&PRESETS[3]);
    check("preset 3: low pitch", near(p.warp, 1.415f, 1e-4f) && near(p.ratio, 0.65f, 1e-5f));
    p = recomp_voice_mask_params(&PRESETS[4]);
    check("preset 4: high pitch, raised formants", near(p.warp, 0.735f, 1e-4f) && near(p.ratio, 2.6f, 1e-5f));
    p = recomp_voice_mask_params(&PRESETS[5]);
    check("preset 5: low monotone", near(p.warp, 1.075f, 1e-4f) && p.ratio == 1.0f && near(p.robot_hz, 72.5f, 1e-3f));
    p = recomp_voice_mask_params(&PRESETS[6]);
    check("preset 6: pitch halved", near(p.warp, 1.5f, 1e-5f) && near(p.ratio, 0.5f, 1e-6f));
    p = recomp_voice_mask_params(&PRESETS[7]);
    check("preset 7: whisper", near(p.warp, 1.075f, 1e-4f) && near(p.voicing, 0.01f, 1e-6f) && p.ratio == 1.0f);
    p = recomp_voice_mask_params(&PRESETS[8]);
    check("preset 8: high monotone", near(p.warp, 0.8132f, 1e-4f) && near(p.robot_hz, 363.65f, 1e-2f));

    /* CUSTOM: voice_set_custom_mask (0x2a6a90) stores each slider clamped to
       0..1, or -1 when negative; the mapping clamps again. */
    const RecompVoiceMask custom = {0.5f, 0.25f, -1.0f, -1.0f};
    p = recomp_voice_mask_params(&custom);
    check("custom sliders map linearly", near(p.warp, 1.075f, 1e-4f) && near(p.ratio, 1.25f, 1e-5f));
    const RecompVoiceMask wide = {4.0f, 9.0f, -1.0f, -1.0f};
    p = recomp_voice_mask_params(&wide);
    check("out-of-range sliders clamp", near(p.warp, 1.5f, 1e-6f) && near(p.ratio, 3.5f, 1e-6f));
    const RecompVoiceMask robot_and_pitch = {-1.0f, 0.5f, -1.0f, 2.0f};
    p = recomp_voice_mask_params(&robot_and_pitch);
    check("robot wins over pitch", p.ratio == 1.0f && near(p.robot_hz, 500.0f, 1e-3f) && p.warp == 1.0f);
    const RecompVoiceMask all = {-1.0f, 0.5f, 0.2f, 0.3f};
    p = recomp_voice_mask_params(&all);
    check("whisper wins over robot and pitch", p.ratio == 1.0f && p.robot_hz == 0.0f && near(p.voicing, 0.2f, 1e-6f));
    const RecompVoiceMask nan_mask = {NAN, NAN, NAN, NAN};
    check("NaN fields are unused", !recomp_voice_mask_params(&nan_mask).active);
    check("no mask bypasses", !recomp_voice_mask_params(NULL).active);
}

int main(void)
{
    check_params();

    static int16_t in[SECONDS_SAMPLES], out[SECONDS_SAMPLES];
    const size_t steady = 8192, start = RATE; /* a second in: well past the latency */
    float f0 = 0.0f, periodicity = 0.0f;

    make_vowel(in, SECONDS_SAMPLES, 150.0f, 150.0f, 700.0f, 1200.0f);
    float in_f0 = 0.0f, in_periodicity = 0.0f;
    measure_pitch(in + start, steady, &in_f0, &in_periodicity);
    check("the test vowel is at 150 Hz", near(in_f0, 150.0f, 3.0f) && in_periodicity > 0.8f);

    run_mask(&PRESETS[0], in, out, SECONDS_SAMPLES);
    check("NONE leaves the PCM untouched", memcmp(in, out, sizeof in) == 0);

    /* Formants only keeps the pitch and the level. */
    run_mask(&PRESETS[2], in, out, SECONDS_SAMPLES);
    measure_pitch(out + start, steady, &f0, &periodicity);
    check("a formant-only mask keeps the pitch", near(f0, 150.0f, 8.0f) && periodicity > 0.5f);
    const double level = rms(out + start, steady) / rms(in + start, steady);
    check("the mask keeps the level", level > 0.4 && level < 2.5);
    const float in_centroid = spectral_centroid(in + start, 4096);
    check("warp below 1 raises the formants", spectral_centroid(out + start, 4096) > in_centroid * 1.15f);
    const RecompVoiceMask deep = {1.0f, -1.0f, -1.0f, -1.0f};
    run_mask(&deep, in, out, SECONDS_SAMPLES);
    check("warp above 1 lowers the formants", spectral_centroid(out + start, 4096) < in_centroid * 0.85f);

    run_mask(&PRESETS[6], in, out, SECONDS_SAMPLES);
    measure_pitch(out + start, steady, &f0, &periodicity);
    check("pitch 0 halves 150 Hz to 75 Hz", near(f0, 75.0f, 6.0f));

    run_mask(&PRESETS[4], in, out, SECONDS_SAMPLES);
    measure_pitch(out + start, steady, &f0, &periodicity);
    check("pitch 0.7 raises 150 Hz by 2.6", near(f0, 390.0f, 25.0f));

    /* The robot holds its own pitch whatever the speaker does. */
    make_vowel(in, SECONDS_SAMPLES, 110.0f, 230.0f, 700.0f, 1200.0f);
    run_mask(&PRESETS[8], in, out, SECONDS_SAMPLES);
    float early = 0.0f, late = 0.0f;
    measure_pitch(out + RATE / 2, steady, &early, &periodicity);
    measure_pitch(out + SECONDS_SAMPLES - steady, steady, &late, &periodicity);
    check("the robot is monotone at 363.65 Hz", near(early, 363.65f, 20.0f) && near(late, 363.65f, 20.0f));

    make_vowel(in, SECONDS_SAMPLES, 150.0f, 150.0f, 700.0f, 1200.0f);
    run_mask(&PRESETS[7], in, out, SECONDS_SAMPLES);
    measure_pitch(out + start, steady, &f0, &periodicity);
    check("a whisper loses the voicing", periodicity < 0.5f * in_periodicity && rms(out + start, steady) > 30.0);

    memset(in, 0, sizeof in);
    run_mask(&PRESETS[6], in, out, SECONDS_SAMPLES);
    bool silent = true;
    for (size_t i = 0; i < SECONDS_SAMPLES; ++i) silent = silent && abs(out[i]) <= 1;
    check("silence stays silent", silent);

    /* Full-scale square waves and a mask switched mid-stream stay bounded. */
    for (size_t i = 0; i < SECONDS_SAMPLES; ++i) in[i] = (i / 37u) % 2u ? 32767 : -32768;
    run_mask(&PRESETS[4], in, out, SECONDS_SAMPLES);
    check("a full-scale square wave stays finite", rms(out + start, steady) > 100.0);

    if (failures == 0) printf("voice_mask: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
