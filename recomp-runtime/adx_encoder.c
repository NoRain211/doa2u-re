/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "adx_encoder.h"
#include "adx_decoder.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { FRAME = RECOMP_ADX_FRAME_BYTES, SAMPLES = RECOMP_ADX_FRAME_SAMPLES, SECTOR = 2048, CUTOFF = 500 };

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }

/* The predictor adx_decoder.c (and the game's library) derives from the cutoff. */
static void coefficients(uint32_t rate, int32_t *coef1, int32_t *coef2)
{
    const float z = cosf(6.28318530718f * (float)CUTOFF / (float)rate);
    const float a = 1.41421353816986f - z, b = 0.414213538169861f;
    const float c = (a - sqrtf((a + b) * (a - b))) / b;
    *coef1 = (int16_t)(c * 8192.0f);
    *coef2 = (int16_t)(c * c * -4096.0f);
}

enum { RECIP_LUT_MAX = 1024 };

static uint64_t scale_recip(int32_t scale, const uint64_t *recip_lut)
{
    if (recip_lut != NULL && (uint32_t)scale <= RECIP_LUT_MAX) return recip_lut[scale];
    return ((1ULL << 40) + (uint64_t)scale - 1u) / (uint64_t)scale;
}

/* Quantises one channel's 32 samples starting at scale, retrying with a larger
   scale if a sample clips. Reciprocal multiplication with a 40-bit shift is
   exact for every scale in [1, 0x8000] and every unclipped residual. */
static void encode_frame_from_scale(const int16_t *in, uint32_t stride, int32_t coef1, int32_t coef2,
    int32_t scale, const uint64_t *recip_lut, int32_t history[2], uint8_t frame[FRAME])
{
    for (;;) {
        int32_t r0 = history[0], r1 = history[1];
        const int32_t half = scale >> 1;
        const int32_t min_d = -8 * scale - half;
        const uint32_t span = (uint32_t)(15 * scale + 2 * half);
        const int32_t pos_bias = 9 * scale + half;
        const int32_t neg_bias = pos_bias - ((scale & 1) ^ 1);
        const uint64_t recip = scale_recip(scale, recip_lut);
        bool clipped = false;
        put16(frame, (uint32_t)(scale - 1));
        for (uint32_t i = 0u; i < SAMPLES / 2u; ++i) {
            int32_t n0, n1;
            {
                const int32_t predicted = (coef1 * r0 + coef2 * r1) >> 12;
                const int32_t d = in[(2u * i) * stride] - predicted;
                if ((uint32_t)(d - min_d) <= span) {
                    n0 = (int32_t)(((uint64_t)(uint32_t)(d + (d < 0 ? neg_bias : pos_bias)) * recip) >> 40) - 9;
                    if (n0 > 7) n0 = 7; else if (n0 < -8) n0 = -8;
                } else {
                    if (scale < 0x8000) { clipped = true; break; }
                    n0 = d > 0 ? 7 : -8;
                }
                int32_t sample = n0 * scale + predicted;
                if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
                r1 = r0;
                r0 = sample;
            }
            {
                const int32_t predicted = (coef1 * r0 + coef2 * r1) >> 12;
                const int32_t d = in[(2u * i + 1u) * stride] - predicted;
                if ((uint32_t)(d - min_d) <= span) {
                    n1 = (int32_t)(((uint64_t)(uint32_t)(d + (d < 0 ? neg_bias : pos_bias)) * recip) >> 40) - 9;
                    if (n1 > 7) n1 = 7; else if (n1 < -8) n1 = -8;
                } else {
                    if (scale < 0x8000) { clipped = true; break; }
                    n1 = d > 0 ? 7 : -8;
                }
                int32_t sample = n1 * scale + predicted;
                if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
                r1 = r0;
                r0 = sample;
            }
            frame[2u + i] = (uint8_t)(((n0 & 15) << 4) | (n1 & 15));
        }
        if (!clipped) {
            history[0] = r0;
            history[1] = r1;
            return;
        }
        scale += scale / 4 + 1;
        if (scale > 0x8000) scale = 0x8000;
    }
}

/* One channel's 32 samples into an 18-byte frame, from and into its history;
   decodes exactly as recomp_adx_decode does (stored scale + 1). */
static void encode_frame(const int16_t *in, uint32_t stride, int32_t coef1, int32_t coef2,
    const uint64_t *recip_lut, int32_t history[2], uint8_t frame[FRAME])
{
    int32_t peak = 0, h0 = history[0], h1 = history[1];
    for (uint32_t i = 0u; i < SAMPLES; ++i) {
        const int32_t s = in[i * stride];
        const int32_t predicted = (coef1 * h0 + coef2 * h1) >> 12;
        const int32_t d = s - predicted;
        const int32_t ad = d < 0 ? -d : d;
        if (ad > peak) peak = ad;
        h1 = h0;
        h0 = s;
    }
    int32_t scale = (peak + 6) / 7;
    if (scale < 1) scale = 1;
    if (scale > 0x8000) scale = 0x8000;
    encode_frame_from_scale(in, stride, coef1, coef2, scale, recip_lut, history, frame);
}

/* Interleaved stereo block: both channels advance together so the predictor's
   loop-carried dependency overlaps across L and R; a channel that clips retries
   straight from its next scale without repeating the peak pass. */
static void encode_stereo_frame(const int16_t *in, int32_t coef1, int32_t coef2,
    const uint64_t *recip_lut, int32_t hL[2], int32_t hR[2], uint8_t *dst)
{
    int32_t peakL = 0, hL0 = hL[0], hL1 = hL[1];
    int32_t peakR = 0, hR0 = hR[0], hR1 = hR[1];
    for (uint32_t i = 0u; i < SAMPLES; ++i) {
        const int32_t sL = in[2u * i], sR = in[2u * i + 1u];
        const int32_t dL = sL - ((coef1 * hL0 + coef2 * hL1) >> 12);
        const int32_t dR = sR - ((coef1 * hR0 + coef2 * hR1) >> 12);
        const int32_t aL = dL < 0 ? -dL : dL, aR = dR < 0 ? -dR : dR;
        if (aL > peakL) peakL = aL;
        if (aR > peakR) peakR = aR;
        hL1 = hL0; hL0 = sL;
        hR1 = hR0; hR0 = sR;
    }
    int32_t scL = (peakL + 6) / 7; if (scL < 1) scL = 1; if (scL > 0x8000) scL = 0x8000;
    int32_t scR = (peakR + 6) / 7; if (scR < 1) scR = 1; if (scR > 0x8000) scR = 0x8000;

    int32_t rL0 = hL[0], rL1 = hL[1], rR0 = hR[0], rR1 = hR[1];
    const int32_t hlfL = scL >> 1, minL = -8 * scL - hlfL;
    const uint32_t spL = (uint32_t)(15 * scL + 2 * hlfL);
    const int32_t pbL = 9 * scL + hlfL, nbL = pbL - ((scL & 1) ^ 1);
    const uint64_t rcL = scale_recip(scL, recip_lut);

    const int32_t hlfR = scR >> 1, minR = -8 * scR - hlfR;
    const uint32_t spR = (uint32_t)(15 * scR + 2 * hlfR);
    const int32_t pbR = 9 * scR + hlfR, nbR = pbR - ((scR & 1) ^ 1);
    const uint64_t rcR = scale_recip(scR, recip_lut);

    put16(dst, (uint32_t)(scL - 1));
    put16(dst + FRAME, (uint32_t)(scR - 1));
    for (uint32_t i = 0u; i < SAMPLES / 2u; ++i) {
        int32_t nL0, nR0, nL1, nR1;
        {
            const int32_t pL = (coef1 * rL0 + coef2 * rL1) >> 12;
            const int32_t pR = (coef1 * rR0 + coef2 * rR1) >> 12;
            const int32_t dL = in[4u * i] - pL;
            const int32_t dR = in[4u * i + 1u] - pR;
            const bool cL = (uint32_t)(dL - minL) > spL;
            const bool cR = (uint32_t)(dR - minR) > spR;
            if (cL | cR) {
                int32_t nextL = cL && scL < 0x8000 ? scL + scL / 4 + 1 : scL;
                int32_t nextR = cR && scR < 0x8000 ? scR + scR / 4 + 1 : scR;
                if (nextL > 0x8000) nextL = 0x8000;
                if (nextR > 0x8000) nextR = 0x8000;
                encode_frame_from_scale(in, 2u, coef1, coef2, nextL, recip_lut, hL, dst);
                encode_frame_from_scale(in + 1, 2u, coef1, coef2, nextR, recip_lut, hR, dst + FRAME);
                return;
            }
            nL0 = (int32_t)(((uint64_t)(uint32_t)(dL + (dL < 0 ? nbL : pbL)) * rcL) >> 40) - 9;
            nR0 = (int32_t)(((uint64_t)(uint32_t)(dR + (dR < 0 ? nbR : pbR)) * rcR) >> 40) - 9;
            if (nL0 > 7) nL0 = 7; else if (nL0 < -8) nL0 = -8;
            if (nR0 > 7) nR0 = 7; else if (nR0 < -8) nR0 = -8;
            int32_t sL = nL0 * scL + pL; if (sL > 32767) sL = 32767; else if (sL < -32768) sL = -32768;
            int32_t sR = nR0 * scR + pR; if (sR > 32767) sR = 32767; else if (sR < -32768) sR = -32768;
            rL1 = rL0; rL0 = sL; rR1 = rR0; rR0 = sR;
        }
        {
            const int32_t pL = (coef1 * rL0 + coef2 * rL1) >> 12;
            const int32_t pR = (coef1 * rR0 + coef2 * rR1) >> 12;
            const int32_t dL = in[4u * i + 2u] - pL;
            const int32_t dR = in[4u * i + 3u] - pR;
            const bool cL = (uint32_t)(dL - minL) > spL;
            const bool cR = (uint32_t)(dR - minR) > spR;
            if (cL | cR) {
                int32_t nextL = cL && scL < 0x8000 ? scL + scL / 4 + 1 : scL;
                int32_t nextR = cR && scR < 0x8000 ? scR + scR / 4 + 1 : scR;
                if (nextL > 0x8000) nextL = 0x8000;
                if (nextR > 0x8000) nextR = 0x8000;
                encode_frame_from_scale(in, 2u, coef1, coef2, nextL, recip_lut, hL, dst);
                encode_frame_from_scale(in + 1, 2u, coef1, coef2, nextR, recip_lut, hR, dst + FRAME);
                return;
            }
            nL1 = (int32_t)(((uint64_t)(uint32_t)(dL + (dL < 0 ? nbL : pbL)) * rcL) >> 40) - 9;
            nR1 = (int32_t)(((uint64_t)(uint32_t)(dR + (dR < 0 ? nbR : pbR)) * rcR) >> 40) - 9;
            if (nL1 > 7) nL1 = 7; else if (nL1 < -8) nL1 = -8;
            if (nR1 > 7) nR1 = 7; else if (nR1 < -8) nR1 = -8;
            int32_t sL = nL1 * scL + pL; if (sL > 32767) sL = 32767; else if (sL < -32768) sL = -32768;
            int32_t sR = nR1 * scR + pR; if (sR > 32767) sR = 32767; else if (sR < -32768) sR = -32768;
            rL1 = rL0; rL0 = sL; rR1 = rR0; rR0 = sR;
        }
        dst[2u + i] = (uint8_t)(((nL0 & 15) << 4) | (nL1 & 15));
        dst[FRAME + 2u + i] = (uint8_t)(((nR0 & 15) << 4) | (nR1 & 15));
    }
    hL[0] = rL0; hL[1] = rL1;
    hR[0] = rR0; hR[1] = rR1;
}

uint8_t *recomp_adx_encode(const int16_t *pcm, uint32_t frames, uint32_t channels, uint32_t sample_rate,
    int64_t loop_start, int64_t loop_end, size_t *size)
{
    if (pcm == NULL || size == NULL || channels == 0u || channels > 2u || sample_rate == 0u) return NULL;
    const bool loop = loop_start >= 0 && loop_end > loop_start && loop_end <= (int64_t)frames;
    /* Silence first, so the loop starts on a frame. */
    const uint32_t lead = loop ? (uint32_t)((SAMPLES - loop_start % SAMPLES) % SAMPLES) : 0u;
    const uint32_t total = frames + lead, blocks = (total + SAMPLES - 1u) / SAMPLES;
    const uint32_t block_bytes = FRAME * channels;
    uint32_t data = 0x24u; /* header, then "(c)CRI" just before the data */
    uint64_t begin_byte = 0u, end_byte = 0u;
    if (loop) {
        const uint64_t before = (uint64_t)(loop_start + lead) / SAMPLES * block_bytes;
        data = 0x2cu + 6u;
        while ((data + before) % SECTOR != 0u) ++data;
        begin_byte = data + before;
        end_byte = data + ((uint64_t)(loop_end + lead) + SAMPLES - 1u) / SAMPLES * block_bytes;
    }
    if ((size_t)blocks > (SIZE_MAX - data - block_bytes) / block_bytes) return NULL; /* 32-bit size_t */
    const size_t bytes = data + (size_t)blocks * block_bytes + block_bytes;
    uint8_t *out = malloc(bytes);
    if (out == NULL) return NULL;
    memset(out, 0, data);
    out[0] = 0x80u;
    put16(out + 2, data - 4u);
    out[4] = 3u;
    out[5] = FRAME;
    out[6] = 4u;
    out[7] = (uint8_t)channels;
    put32(out + 8, sample_rate);
    put32(out + 0x0c, total);
    put16(out + 0x10, CUTOFF);
    out[0x12] = 3u;
    if (loop) {
        put16(out + 0x14, lead);
        put16(out + 0x16, 1u);
        put32(out + 0x18, 1u);
        put32(out + 0x1c, (uint32_t)(loop_start + lead));
        put32(out + 0x20, (uint32_t)begin_byte);
        put32(out + 0x24, (uint32_t)(loop_end + lead));
        put32(out + 0x28, (uint32_t)end_byte);
    }
    memcpy(out + data - 6u, "(c)CRI", 6u);

    int32_t coef1, coef2, history[2][2] = {{0}};
    coefficients(sample_rate, &coef1, &coef2);
    uint64_t recip_table[RECIP_LUT_MAX + 1];
    const uint64_t *recip_lut = NULL;
    if (blocks > 256u) {
        recip_table[0] = 0u;
        for (uint32_t s = 1u; s <= RECIP_LUT_MAX; ++s)
            recip_table[s] = ((1ULL << 40) + (uint64_t)s - 1u) / (uint64_t)s;
        recip_lut = recip_table;
    }
    int16_t block[SAMPLES * 2];
    const uint32_t full_start = (lead + SAMPLES - 1u) / SAMPLES;
    const uint32_t full_end = total / SAMPLES;
    for (uint32_t b = 0u; b < blocks; ++b) {
        const int16_t *src;
        if (b >= full_start && b < full_end) {
            src = pcm + ((size_t)b * SAMPLES - lead) * channels;
        } else {
            for (uint32_t i = 0u; i < SAMPLES; ++i) {
                const int64_t at = (int64_t)b * SAMPLES + i - lead;
                for (uint32_t ch = 0u; ch < channels; ++ch)
                    block[i * channels + ch] = at >= 0 && at < (int64_t)frames ? pcm[(size_t)at * channels + ch] : 0;
            }
            src = block;
        }
        uint8_t *dst = out + data + (size_t)b * block_bytes;
        if (channels == 2u) {
            encode_stereo_frame(src, coef1, coef2, recip_lut, history[0], history[1], dst);
        } else {
            encode_frame(src, 1u, coef1, coef2, recip_lut, history[0], dst);
        }
    }
    /* The end marker: a frame whose scale reads 0x8001. */
    uint8_t *end = out + data + (size_t)blocks * block_bytes;
    memset(end, 0, block_bytes);
    end[0] = 0x80u;
    end[1] = 0x01u;
    end[3] = (uint8_t)(block_bytes - 4u);
    *size = bytes;
    return out;
}

/* ---- WAV ------------------------------------------------------------------ */

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

int16_t *recomp_wav_read(const uint8_t *data, size_t size, uint32_t *frames, uint32_t *channels,
    uint32_t *sample_rate, int64_t *loop_start, int64_t *loop_end)
{
    *loop_start = *loop_end = -1;
    if (size < 12u || memcmp(data, "RIFF", 4u) != 0 || memcmp(data + 8, "WAVE", 4u) != 0) return NULL;
    uint32_t format = 0u, count = 0u, rate = 0u, bits = 0u;
    const uint8_t *samples = NULL;
    size_t sample_bytes = 0u;
    for (size_t at = 12u; at + 8u <= size;) {
        const uint32_t length = le32(data + at + 4);
        const uint8_t *body = data + at + 8;
        const size_t available = size - at - 8u < length ? size - at - 8u : length;
        if (memcmp(data + at, "fmt ", 4u) == 0 && available >= 16u) {
            format = le16(body);
            count = le16(body + 2);
            rate = le32(body + 4);
            bits = le16(body + 14);
            if (format == 0xfffeu && available >= 26u) format = le16(body + 24); /* WAVE_FORMAT_EXTENSIBLE */
        } else if (memcmp(data + at, "data", 4u) == 0) {
            samples = body;
            sample_bytes = available;
        } else if (memcmp(data + at, "smpl", 4u) == 0 && available >= 36u + 24u && le32(body + 28) > 0u) {
            *loop_start = le32(body + 36 + 8);
            *loop_end = (int64_t)le32(body + 36 + 12) + 1; /* smpl's end is inclusive */
        }
        /* A chunk that runs past the buffer ends the walk. The step is summed in
           64 bits: on a 32-bit size_t an odd length of 0xFFFFFFFF would wrap to
           0 in the advance and step into the oversized chunk's body. */
        const uint64_t step = (uint64_t)length + (length & 1u);
        if (step > (uint64_t)(size - at - 8u)) break;
        at += 8u + (size_t)step;
    }
    const bool integer = format == 1u && (bits == 8u || bits == 16u || bits == 24u || bits == 32u);
    const bool real = format == 3u && bits == 32u;
    if (samples == NULL || count == 0u || count > 2u || rate == 0u || (!integer && !real)) return NULL;
    const uint32_t width = bits / 8u, n = (uint32_t)(sample_bytes / (width * count));
    const size_t total_samples = (size_t)n * count;
    int16_t *out = malloc(total_samples * sizeof *out + 1u);
    if (out == NULL) return NULL;
    if (real) {
        for (size_t i = 0u; i < total_samples; ++i) {
            float f;
            memcpy(&f, samples + i * 4u, 4u);
            out[i] = (int16_t)lrintf((f > 1.0f ? 1.0f : f < -1.0f ? -1.0f : f) * 32767.0f);
        }
    } else if (width == 2u) {
        for (size_t i = 0u; i < total_samples; ++i) out[i] = (int16_t)le16(samples + i * 2u);
    } else if (width == 1u) {
        for (size_t i = 0u; i < total_samples; ++i) out[i] = (int16_t)(((int32_t)samples[i] - 128) << 8);
    } else if (width == 3u) {
        for (size_t i = 0u; i < total_samples; ++i) {
            const uint8_t *p = samples + i * 3u;
            out[i] = (int16_t)((int32_t)((uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 16);
        }
    } else {
        for (size_t i = 0u; i < total_samples; ++i) out[i] = (int16_t)((int32_t)le32(samples + i * 4u) >> 16);
    }
    if (*loop_end > (int64_t)n || *loop_start >= *loop_end) *loop_start = *loop_end = -1;
    *frames = n;
    *channels = count;
    *sample_rate = rate;
    return out;
}
