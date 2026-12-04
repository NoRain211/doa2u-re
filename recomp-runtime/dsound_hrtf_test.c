#include "dsound_hrtf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "FAIL dsound hrtf: %s\n", what);
        exit(1);
    }
}

static float ref_tap(const float *hist, uint32_t head, const int8_t *ear, int delay)
{
    float sum = 0.0f;
    for (int k = 0; k < RECOMP_HRTF_TAPS; ++k) {
        const uint8_t t = (uint8_t)ear[k];
        const int e = (t >> 4) & 7, m = t & 15;
        float g = (float)(e ? (16 + m) << (e - 1) : m) / 2048.0f;
        if (t & 0x80u) g = -g;
        sum += g * hist[(head - (uint32_t)(k + delay)) % RECOMP_HRTF_HISTORY];
    }
    return sum;
}

int main(void)
{
    static uint8_t bank[2222 * 32], map[61 * 31 * 2];
    float azimuth, elevation;

    recomp_hrtf_angles(1.0f, 0.0f, 0.0f, &azimuth, &elevation);
    check(azimuth == 90.0f && elevation == 0.0f, "right");
    recomp_hrtf_angles(-1.0f, 0.0f, 1.0f, &azimuth, &elevation);
    check(azimuth == -45.0f, "front left diagonal");
    recomp_hrtf_angles(0.0f, 0.0f, -1.0f, &azimuth, &elevation);
    check(azimuth == 180.0f, "behind");
    recomp_hrtf_angles(0.0f, -1.0f, 0.0f, &azimuth, &elevation);
    check(azimuth == 0.0f && elevation == -90.0f, "below");

    /* Azimuth 30 at elevation 0 is map row 10, column 15; point it at pair 4. */
    map[2 * (10 * 31 + 15)] = 8;
    bank[8 * 32] = 0x40;     /* ear0 tap 0: exponent 4, mantissa 0 = 1/16 */
    bank[8 * 32 + 31] = 3;   /* ear0 delay byte */
    bank[9 * 32 + 2] = 0x20; /* ear1 tap 2: exponent 2, mantissa 0 = 1/64 */
    RecompHrtfFilter right = recomp_hrtf_lookup(bank, map, 30.0f, 0.0f, false);
    check(right.left == (const int8_t *)bank + 8 * 32 && right.delay == 3, "right-side source delays left ear");
    RecompHrtfFilter left = recomp_hrtf_lookup(bank, map, -31.0f, 0.0f, false);
    check(left.left == right.right && left.right == right.left && left.delay == -3, "left side mirrors ears");
    /* Surround folds azimuth 150 onto the front response at 30. */
    check(recomp_hrtf_lookup(bank, map, 150.0f, 0.0f, true).left == right.left, "surround folds rear");
    check(recomp_hrtf_lookup(bank, map, 150.0f, 0.0f, false).left != right.left, "stereo keeps rear");
    /* 5849 truncates 1.5 + 1.5 to 3 (row 1); 3936's rounding chose row 0. */
    map[2 * (1 * 31 + 15)] = 10;
    check(recomp_hrtf_lookup(bank, map, 1.5f, 0.0f, false).left == (const int8_t *)bank + 10 * 32,
        "integer quantization ties truncate");

    /* A 48 kHz impulse comes out as each ear's taps, the far ear delayed. */
    RecompHrtfVoice voice;
    memset(&voice, 0, sizeof voice);
    voice.filter = voice.rendered = right;
    int16_t input[24] = {0, 27100};
    float out[72];
    check(recomp_hrtf_render(&voice, input, 24, 48000, out, 24) == 24, "frame count");
    /* Output n is input n-5 (resampler latency). Taps apply unnormalized. */
    check(out[3 * 8] == 0.0f && fabsf(out[3 * 9] - 27100.0f / 16.0f / 32768.0f) < 0.000001f,
        "left: tap 0 after 3-sample delay");
    check(fabsf(out[3 * 8 + 1] - 27100.0f / 64.0f / 32768.0f) < 0.000001f, "right: tap 2, undelayed");
    check(fabsf(out[3 * 6 + 2] - 27100.0f / 32768.0f) < 0.000001f && out[3 * 7 + 2] == 0.0f &&
        out[3 * 5 + 2] == 0.0f,
        "third channel is the unfiltered voice");

    /* 24 kHz input doubles the frame count. */
    memset(&voice, 0, sizeof voice);
    voice.filter = voice.rendered = right;
    check(recomp_hrtf_render(&voice, input, 8, 24000, out, 8) == 8, "upsampled pieces stop at capacity");

    /* 8-point Lagrange keeps a 16 kHz voice's top octave: a 6 kHz tone loses
       1.3 dB (linear interpolation lost 4). */
    {
        static int16_t tone[1600];
        static float wide[3 * 4800];
        for (int i = 0; i < 1600; ++i) tone[i] = (int16_t)(16000.0 * sin(2.0 * 3.14159265358979 * 6000.0 * i / 16000.0));
        memset(&voice, 0, sizeof voice);
        voice.filter = voice.rendered = right;
        check(recomp_hrtf_render(&voice, tone, 1600, 16000, wide, 4800) >= 4700, "tone frames");
        double energy = 0.0;
        for (int i = 1000; i < 4000; ++i) energy += (double)wide[3 * i + 2] * wide[3 * i + 2];
        const double rms = sqrt(energy / 3000.0), expected = 16000.0 / 32768.0 / sqrt(2.0);
        check(fabs(20.0 * log10(rms / expected)) < 2.0, "6 kHz tone keeps its level");
    }

    /* 0x7F is the largest tap (31/32); bit 7 is a sign, not two's complement. */
    const int8_t largest[32] = {0x7F};
    const int8_t negative[32] = {(int8_t)0xFF};
    memset(&voice, 0, sizeof voice);
    voice.filter = voice.rendered = (RecompHrtfFilter){largest, negative, 0};
    for (int i = 0; i < 24; ++i) input[i] = 32767;
    check(recomp_hrtf_render(&voice, input, 24, 48000, out, 24) == 24 &&
        fabsf(out[33] - 31.0f / 32.0f * 32767.0f / 32768.0f) < 0.000001f &&
        fabsf(out[34] + 31.0f / 32.0f * 32767.0f / 32768.0f) < 0.000001f, "taps are sign-magnitude floats");

    /* A filter change steps in over 32 output samples, even across calls. */
    memset(&voice, 0, sizeof voice);
    voice.rendered = (RecompHrtfFilter){largest, NULL, 0};
    voice.filter = (RecompHrtfFilter){negative, NULL, 0};
    check(recomp_hrtf_render(&voice, input, 16, 48000, out, 16) == 16 && voice.fade == 16u &&
        voice.rendered.left == largest, "fade is halfway after 16 samples");
    check(recomp_hrtf_render(&voice, input, 16, 48000, out, 16) == 16 && voice.fade == 0u &&
        voice.rendered.left == negative, "fade completes at 32 samples");

    /* xtalkamp effect 14: a left-ear impulse reaches the right ear 11 samples
       later scaled by the feed, then decays by the pole. */
    const float pole = (float)0x7645a1 / 0x800000, feed = (float)(0xf88313 - 0x1000000) / 0x800000;
    int16_t impulse[24] = {0, 27100};
    float ringing[72];
    memset(&voice, 0, sizeof voice);
    voice.filter = voice.rendered = (RecompHrtfFilter){largest, NULL, 0};
    check(recomp_hrtf_render(&voice, impulse, 24, 48000, ringing, 24) == 24, "canceller frames");
    const float direct = 31.0f / 32.0f * 27100.0f / 32768.0f;
    check(fabsf(ringing[3 * 6] - direct) < 0.000001f && ringing[3 * 16 + 1] == 0.0f &&
        fabsf(ringing[3 * 17 + 1] - feed * direct) < 0.000001f &&
        fabsf(ringing[3 * 18 + 1] - pole * feed * direct) < 0.000001f, "crosstalk canceller");

    /* Full 31-tap convolution + fractional Lagrange + crossfade + history wraparound
       against a naive scalar reference implementation. */
    {
        int8_t ear_a_l[32], ear_a_r[32], ear_b_l[32], ear_b_r[32];
        for (int k = 0; k < 31; ++k) {
            ear_a_l[k] = (int8_t)(((k & 1) ? 0x80 : 0x00) | ((k % 6) << 4) | ((k * 3 + 1) & 15));
            ear_a_r[k] = (int8_t)(((k & 2) ? 0x80 : 0x00) | (((k + 2) % 6) << 4) | ((k * 5 + 3) & 15));
            ear_b_l[k] = (int8_t)((((k + 1) & 1) ? 0x80 : 0x00) | (((k + 1) % 6) << 4) | ((k * 7 + 2) & 15));
            ear_b_r[k] = (int8_t)(((k & 4) ? 0x80 : 0x00) | (((k + 3) % 6) << 4) | ((k * 11 + 5) & 15));
        }
        ear_a_l[31] = 17;
        ear_a_r[31] = 0;
        ear_b_l[31] = -13;
        ear_b_r[31] = 0;
        int16_t src[220];
        for (int i = 0; i < 220; ++i)
            src[i] = (int16_t)(18000.0 * sin(2.0 * 3.14159265358979 * 1370.0 * i / 22050.0) +
                6000.0 * cos(2.0 * 3.14159265358979 * 4120.0 * i / 22050.0));
        RecompHrtfVoice fast;
        memset(&fast, 0, sizeof fast);
        fast.rendered = (RecompHrtfFilter){ear_a_l, ear_a_r, 17};
        fast.filter = (RecompHrtfFilter){ear_b_l, ear_b_r, -13};
        float got[3 * 512];
        const uint32_t n1 = recomp_hrtf_render(&fast, src, 40, 22050, got, 100);
        const uint32_t n2 = recomp_hrtf_render(&fast, src + 40, 180, 22050, got + 3u * n1, 512u - n1);
        const uint32_t total = n1 + n2;
        check(total > 350 && fast.fade == 0u && fast.rendered.left == ear_b_l, "wraparound crossfade completed");

        /* Naive scalar reference. */
        float ref_hist[RECOMP_HRTF_HISTORY] = {0};
        float ref_src[RECOMP_HRTF_LAGRANGE_TAPS] = {0};
        uint32_t ref_head = 0u, ref_shead = 0u, ref_fade = 0u, ref_w = 0u, ref_c = 0u;
        double ref_phase = 0.0;
        RecompXtalk ref_xtalk;
        memset(&ref_xtalk, 0, sizeof ref_xtalk);
        RecompHrtfFilter ref_from = {ear_a_l, ear_a_r, 17}, ref_to = {ear_b_l, ear_b_r, -13};
        const double step = 22050.0 / RECOMP_HRTF_RATE;
        for (uint32_t pass = 0; pass < 2; ++pass) {
            const uint32_t end_c = pass == 0 ? 40u : 220u;
            const uint32_t end_w = pass == 0 ? 100u : 512u;
            while (ref_c < end_c && ref_w < end_w) {
                if (ref_phase >= 1.0) {
                    ref_shead = (ref_shead + 1u) % RECOMP_HRTF_LAGRANGE_TAPS;
                    ref_src[ref_shead] = src[ref_c++];
                    ref_phase -= 1.0;
                    continue;
                }
                double t = 3.0 + ref_phase, sum = 0.0;
                for (int j = 0; j < 8; ++j) {
                    double w = 1.0;
                    for (int m = 0; m < 8; ++m) if (m != j) w *= (t - m) / (double)(j - m);
                    sum += w * ref_src[(ref_shead + 1u + (uint32_t)j) % 8u];
                }
                ref_head = (ref_head + 1u) % RECOMP_HRTF_HISTORY;
                ref_hist[ref_head] = (float)sum;
                ref_phase += step;
                float l = ref_tap(ref_hist, ref_head, ref_to.left, ref_to.delay > 0 ? ref_to.delay : 0);
                float r = ref_tap(ref_hist, ref_head, ref_to.right, ref_to.delay < 0 ? -ref_to.delay : 0);
                if (ref_from.left != ref_to.left || ref_from.right != ref_to.right || ref_from.delay != ref_to.delay) {
                    const float mix = (float)++ref_fade / 32.0f;
                    l = l * mix + ref_tap(ref_hist, ref_head, ref_from.left, ref_from.delay > 0 ? ref_from.delay : 0) * (1.0f - mix);
                    r = r * mix + ref_tap(ref_hist, ref_head, ref_from.right, ref_from.delay < 0 ? -ref_from.delay : 0) * (1.0f - mix);
                    if (ref_fade == 32u) ref_from = ref_to;
                }
                recomp_xtalk_process(&ref_xtalk, &l, &r);
                check(fabsf(got[3u * ref_w] - l / 32768.0f) < 0.00001f, "reference left match");
                check(fabsf(got[3u * ref_w + 1u] - r / 32768.0f) < 0.00001f, "reference right match");
                check(fabsf(got[3u * ref_w + 2u] - ref_hist[ref_head] / 32768.0f) < 0.00001f, "reference mono match");
                ++ref_w;
            }
            while (ref_c < end_c) {
                ref_shead = (ref_shead + 1u) % RECOMP_HRTF_LAGRANGE_TAPS;
                ref_src[ref_shead] = src[ref_c++];
                ref_phase -= 1.0;
            }
        }
        check(ref_w == total, "reference frame count");

        /* Zero out_frames still consumes input and advances phase. */
        double phase_before = fast.phase;
        check(recomp_hrtf_render(&fast, src, 3, 22050, NULL, 0) == 0 &&
            fabs(fast.phase - (phase_before - 3.0)) < 1e-12, "zero output still consumes input");
    }
    puts("PASS dsound hrtf angles, lookup, mirroring, delay, render");
    return 0;
}
