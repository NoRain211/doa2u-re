#include "dsound_hrtf.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define RECOMP_HRTF_SSE2 1
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#define RECOMP_HRTF_NEON 1
#include <arm_neon.h>
#endif

enum { FADE_STEPS = 32 };

/* The APU resamples in hardware with 8-point Lagrange interpolation (retail
   measurements, xemu PR 3105), between the two middle points of the window.
   Whole positions return a source sample exactly. Prefix/suffix products with
   precomputed inverse denominators avoid nested loops and divisions. */
static float resample(const RecompHrtfVoice *voice)
{
    static const double inv_denom[RECOMP_HRTF_LAGRANGE_TAPS] = {
        -1.0 / 5040.0,  1.0 / 720.0, -1.0 / 240.0,  1.0 / 144.0,
        -1.0 / 144.0,   1.0 / 240.0, -1.0 / 720.0,  1.0 / 5040.0
    };
    const double t = (RECOMP_HRTF_LAGRANGE_TAPS / 2 - 1) + voice->phase;
    double d[RECOMP_HRTF_LAGRANGE_TAPS];
    double pref[RECOMP_HRTF_LAGRANGE_TAPS], suff[RECOMP_HRTF_LAGRANGE_TAPS];
    for (int j = 0; j < RECOMP_HRTF_LAGRANGE_TAPS; ++j) d[j] = t - j;
    pref[0] = 1.0;
    for (int j = 1; j < RECOMP_HRTF_LAGRANGE_TAPS; ++j) pref[j] = pref[j - 1] * d[j - 1];
    suff[RECOMP_HRTF_LAGRANGE_TAPS - 1] = 1.0;
    for (int j = RECOMP_HRTF_LAGRANGE_TAPS - 2; j >= 0; --j) suff[j] = suff[j + 1] * d[j + 1];
    double sum = 0.0;
    for (int j = 0; j < RECOMP_HRTF_LAGRANGE_TAPS; ++j) {
        const double weight = pref[j] * suff[j] * inv_denom[j];
        sum += weight * voice->source[(voice->source_head + 1u + (uint32_t)j) & (RECOMP_HRTF_LAGRANGE_TAPS - 1u)];
    }
    return (float)sum;
}

static void push_source(RecompHrtfVoice *voice, int16_t sample)
{
    voice->source_head = (voice->source_head + 1u) & (RECOMP_HRTF_LAGRANGE_TAPS - 1u);
    voice->source[voice->source_head] = sample;
}

void recomp_hrtf_angles(float x, float y, float z, float *azimuth, float *elevation)
{
    /* 5849 0x36662F: piecewise ratio approximations, not atan2/asin. */
    float h = sqrtf(x * x + z * z), ax = fabsf(x), az = fabsf(z), ay = fabsf(y);
    float a = 0.0f, e;

    if (h != 0.0f) {
        a = az > ax ? 45.0f * ax / az : 90.0f - 45.0f * az / ax;
        if (z < 0.0f) a = 180.0f - a;
        if (x < 0.0f) a = -a;
    }
    if (h == 0.0f && ay == 0.0f) e = 0.0f;
    else e = ay < h ? 45.0f * ay / h : 90.0f - 45.0f * h / ay;
    *azimuth = a;
    *elevation = y < 0.0f ? -e : e;
}

/* 5849 0x36B5F2: CVTTSS2SI truncation toward zero. */
static int quantize(float t)
{
    return (int)t;
}

RecompHrtfFilter recomp_hrtf_lookup(const uint8_t *bank, const uint8_t *map,
    float azimuth, float elevation, bool fold_rear)
{
    /* 5849 0x366BFE; 0x369CAE sets fold_rear for surround or AC3 speakers. */
    int e = 6 * (quantize(elevation + (elevation >= 0.0f ? 3.0f : -3.0f)) / 6);
    int a = 0;
    if (e < -90 || e > 90) e = 0;
    if (abs(e) != 90) {
        int step = abs(e) > 60 ? 12 : abs(e) > 30 ? 6 : 3;
        a = step * (quantize(fabsf(azimuth) + step / 2.0f) / step);
        if (fold_rear && a > 90) a = 180 - a;
        if (a < 0 || a > 180) a = 0;
    }
    const uint8_t *entry = map + 2 * ((a / 3) * 31 + (e + 90) / 6);
    const int8_t *ear0 = (const int8_t *)bank + 32 * (entry[0] | entry[1] << 8);
    /* 0x369CAE: the canonical record's delay byte, negated with the ears. */
    if (azimuth >= 0.0f) return (RecompHrtfFilter){ear0, ear0 + 32, ear0[31]};
    return (RecompHrtfFilter){ear0 + 32, ear0, -ear0[31]};
}

/* 5849 hrtf_upload_voice_entry (0x369CAE) writes the table bytes unchanged to
   the APU HRIR registers, so the encoding is the APU's. Each tap is a sign bit,
   3-bit exponent and 4-bit mantissa (1/2048 to 31/32): of the readings tried
   on DOA2's own bank, only this one makes the near ear louder than the far
   ear at every elevation-0 azimuth, with the difference growing toward high
   frequencies. Taps apply unnormalized; the absolute scale is unconfirmed. */
static float tap_gain(int8_t tap)
{
    const uint8_t t = (uint8_t)tap;
    const int e = (t >> 4) & 7, m = t & 15;
    const float v = (float)(e ? (16 + m) << (e - 1) : m) / 2048.0f;
    return t & 0x80u ? -v : v;
}

/* Decode the 31 taps in reversed order so convolution is a contiguous forward
   dot product against a mirrored history ring; slot 31 pads to 32 floats. */
static void decode_taps(const int8_t *ear, float out[32])
{
    for (int k = 0; k < RECOMP_HRTF_TAPS; ++k) out[RECOMP_HRTF_TAPS - 1 - k] = tap_gain(ear[k]);
    out[RECOMP_HRTF_TAPS] = 0.0f;
}

static float dot32(const float *hist, const float *taps)
{
#if defined(RECOMP_HRTF_SSE2)
    __m128 acc0 = _mm_setzero_ps();
    __m128 acc1 = _mm_setzero_ps();
    for (int i = 0; i < 32; i += 8) {
        acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(hist + i), _mm_loadu_ps(taps + i)));
        acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(hist + i + 4), _mm_loadu_ps(taps + i + 4)));
    }
    __m128 sum = _mm_add_ps(acc0, acc1);
    sum = _mm_add_ps(sum, _mm_movehl_ps(sum, sum));
    sum = _mm_add_ss(sum, _mm_shuffle_ps(sum, sum, 1));
    return _mm_cvtss_f32(sum);
#elif defined(RECOMP_HRTF_NEON)
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    for (int i = 0; i < 32; i += 8) {
        acc0 = vmlaq_f32(acc0, vld1q_f32(hist + i), vld1q_f32(taps + i));
        acc1 = vmlaq_f32(acc1, vld1q_f32(hist + i + 4), vld1q_f32(taps + i + 4));
    }
    float32x4_t sum = vaddq_f32(acc0, acc1);
    float32x2_t pair = vadd_f32(vget_low_f32(sum), vget_high_f32(sum));
    return vget_lane_f32(vpadd_f32(pair, pair), 0);
#else
    float sum = 0.0f;
    for (int i = 0; i < RECOMP_HRTF_TAPS; ++i) sum += hist[i] * taps[i];
    return sum;
#endif
}

static float convolve_ear(const float *hist, uint32_t head, const float *taps, int delay)
{
    const uint32_t base = (head - (uint32_t)delay - (RECOMP_HRTF_TAPS - 1u)) & (RECOMP_HRTF_HISTORY - 1u);
    return dot32(hist + base, taps);
}

typedef struct PreparedFilter {
    float left[32], right[32];
    int left_delay, right_delay;
    bool has_left, has_right;
} PreparedFilter;

static void prepare_filter(RecompHrtfFilter filter, PreparedFilter *out)
{
    out->has_left = filter.left != NULL;
    out->has_right = filter.right != NULL;
    out->left_delay = filter.delay > 0 ? filter.delay : 0;
    out->right_delay = filter.delay < 0 ? -filter.delay : 0;
    if (out->has_left) decode_taps(filter.left, out->left);
    if (out->has_right) decode_taps(filter.right, out->right);
}

static void eval_filter(const float *hist, uint32_t head, const PreparedFilter *filter, float *left, float *right)
{
    *left = filter->has_left ? convolve_ear(hist, head, filter->left, filter->left_delay) : 0.0f;
    *right = filter->has_right ? convolve_ear(hist, head, filter->right, filter->right_delay) : 0.0f;
}

/* The effect writes these 24-bit coefficients on its first frame. DSOUND gives
   both ears of a pair one route gain, so filtering each source equals
   filtering the summed bins. */
void recomp_xtalk_process(RecompXtalk *xtalk, float *left, float *right)
{
    const float pole = RECOMP_XTALK_POLE, feed = RECOMP_XTALK_FEED;
    float *past_left = &xtalk->past[0][xtalk->head];
    float *past_right = &xtalk->past[1][xtalk->head];
    xtalk->state[1] = pole * xtalk->state[1] + feed * *past_left;
    xtalk->state[0] = pole * xtalk->state[0] + feed * *past_right;
    *left += xtalk->state[0];
    *right += xtalk->state[1];
    *past_left = *left;
    *past_right = *right;
    if (++xtalk->head == RECOMP_XTALK_DELAY) xtalk->head = 0u;
}

void recomp_xtalk_process_block(RecompXtalk *xtalk, float *pcm, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; ++i)
        recomp_xtalk_process(xtalk, &pcm[2u * i], &pcm[2u * i + 1u]);
}

uint32_t recomp_hrtf_render(RecompHrtfVoice *voice, const int16_t *input,
    uint32_t input_frames, uint32_t source_rate, float *out, uint32_t out_frames)
{
    const double step = (double)source_rate / RECOMP_HRTF_RATE;
    uint32_t written = 0u, consumed = 0u;

    if (input_frames == 0u) return 0u;
    if (out_frames == 0u) {
        while (consumed < input_frames) push_source(voice, input[consumed++]), voice->phase -= 1.0;
        return 0u;
    }

    const RecompHrtfFilter from_raw = voice->rendered, to_raw = voice->filter;
    bool fading = from_raw.left != to_raw.left || from_raw.right != to_raw.right || from_raw.delay != to_raw.delay;
    PreparedFilter to, from;
    prepare_filter(to_raw, &to);
    if (fading) prepare_filter(from_raw, &from);

    float hist[2 * RECOMP_HRTF_HISTORY];
    memcpy(hist, voice->history, sizeof(voice->history));
    memcpy(hist + RECOMP_HRTF_HISTORY, voice->history, sizeof(voice->history));
    const float inv_scale = 1.0f / 32768.0f;

    while (consumed < input_frames && written < out_frames) {
        if (voice->phase >= 1.0) {
            push_source(voice, input[consumed++]);
            voice->phase -= 1.0;
            continue;
        }
        const uint32_t head = (voice->head + 1u) & (RECOMP_HRTF_HISTORY - 1u);
        const float sample = resample(voice);
        voice->head = head;
        hist[head] = sample;
        hist[head + RECOMP_HRTF_HISTORY] = sample;
        voice->phase += step;

        float left, right;
        eval_filter(hist, head, &to, &left, &right);
        /* The APU steps a new filter's taps in over 32 samples (one frame). */
        if (fading) {
            float old_left, old_right;
            eval_filter(hist, head, &from, &old_left, &old_right);
            const float mix = (float)++voice->fade / FADE_STEPS;
            left = left * mix + old_left * (1.0f - mix);
            right = right * mix + old_right * (1.0f - mix);
            if (voice->fade == FADE_STEPS) {
                voice->rendered = to_raw;
                voice->fade = 0u;
                fading = false;
            }
        } else {
            voice->fade = 0u;
        }
        recomp_xtalk_process(&voice->xtalk, &left, &right);
        out[3u * written] = left * inv_scale;
        out[3u * written + 1u] = right * inv_scale;
        out[3u * written + 2u] = sample * inv_scale;
        ++written;
    }
    if (written > 0u) memcpy(voice->history, hist, sizeof(voice->history));
    while (consumed < input_frames) push_source(voice, input[consumed++]), voice->phase -= 1.0;
    return written;
}
