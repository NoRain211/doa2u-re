#include "adx_decoder.h"

#include <math.h>
#include <string.h>

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }

uint32_t recomp_adx_open(RecompAdxDecoder *decoder, const uint8_t *bytes, uint32_t size)
{
    memset(decoder, 0, sizeof *decoder);
    if (size < 0x14u || be16(bytes) != 0x8000u) return 0u;
    const uint32_t data = be16(bytes + 2) + 4u;
    if (data > size || data < 0x14u || memcmp(bytes + data - 6u, "(c)CRI", 6u) != 0) return 0u;
    const uint32_t channels = bytes[7], rate = be32(bytes + 8), cutoff = be16(bytes + 0x10);
    if (bytes[4] != 3u || bytes[5] != RECOMP_ADX_FRAME_BYTES || bytes[6] != 4u || bytes[0x13] != 0u ||
        channels == 0u || channels > RECOMP_ADX_MAX_CHANNELS || rate == 0u || cutoff == 0u)
        return 0u;
    /* The library computes the predictor in float from the high-pass cutoff. */
    const float z = cosf(6.28318530718f * (float)cutoff / (float)rate);
    const float a = 1.41421353816986f - z, b = 0.414213538169861f;
    const float c = (a - sqrtf((a + b) * (a - b))) / b;
    decoder->channels = channels;
    decoder->sample_rate = rate;
    decoder->total_samples = be32(bytes + 0x0c);
    decoder->coef1 = (int16_t)(c * 8192.0f);
    decoder->coef2 = (int16_t)(c * c * -4096.0f);
    return data;
}

uint32_t recomp_adx_decode(RecompAdxDecoder *decoder, const uint8_t *frames,
    int16_t out[RECOMP_ADX_FRAME_SAMPLES * RECOMP_ADX_MAX_CHANNELS])
{
    if (decoder->ended || decoder->decoded >= decoder->total_samples) return 0u;
    /* An end marker replaces the next frame's scale. */
    if (frames[0] == 0x80u && frames[1] == 0x01u) {
        decoder->ended = true;
        return 0u;
    }
    const int32_t coef1 = decoder->coef1, coef2 = decoder->coef2;
    if (decoder->channels == 2u) {
        const uint8_t *f0 = frames, *f1 = frames + RECOMP_ADX_FRAME_BYTES;
        const int32_t s0 = (int16_t)be16(f0) + 1;
        const int32_t s1 = (int16_t)be16(f1) + 1;
        int32_t h0_0 = decoder->history[0][0], h0_1 = decoder->history[0][1];
        int32_t h1_0 = decoder->history[1][0], h1_1 = decoder->history[1][1];
        for (uint32_t i = 0u; i < RECOMP_ADX_FRAME_SAMPLES / 2u; ++i) {
            const uint8_t b0 = f0[2u + i], b1 = f1[2u + i];
            const int32_t n0a = (int32_t)((b0 >> 4) ^ 8) - 8;
            const int32_t n1a = (int32_t)((b1 >> 4) ^ 8) - 8;
            int32_t v0 = n0a * s0 + ((coef1 * h0_0 + coef2 * h0_1) >> 12);
            int32_t v1 = n1a * s1 + ((coef1 * h1_0 + coef2 * h1_1) >> 12);
            if (v0 > 32767) v0 = 32767; else if (v0 < -32768) v0 = -32768;
            if (v1 > 32767) v1 = 32767; else if (v1 < -32768) v1 = -32768;
            out[4u * i + 0u] = (int16_t)v0;
            out[4u * i + 1u] = (int16_t)v1;
            h0_1 = h0_0; h0_0 = v0;
            h1_1 = h1_0; h1_0 = v1;

            const int32_t n0b = (int32_t)((b0 & 0x0f) ^ 8) - 8;
            const int32_t n1b = (int32_t)((b1 & 0x0f) ^ 8) - 8;
            v0 = n0b * s0 + ((coef1 * h0_0 + coef2 * h0_1) >> 12);
            v1 = n1b * s1 + ((coef1 * h1_0 + coef2 * h1_1) >> 12);
            if (v0 > 32767) v0 = 32767; else if (v0 < -32768) v0 = -32768;
            if (v1 > 32767) v1 = 32767; else if (v1 < -32768) v1 = -32768;
            out[4u * i + 2u] = (int16_t)v0;
            out[4u * i + 3u] = (int16_t)v1;
            h0_1 = h0_0; h0_0 = v0;
            h1_1 = h1_0; h1_0 = v1;
        }
        decoder->history[0][0] = h0_0; decoder->history[0][1] = h0_1;
        decoder->history[1][0] = h1_0; decoder->history[1][1] = h1_1;
    } else {
        const uint32_t channels = decoder->channels;
        for (uint32_t ch = 0u; ch < channels; ++ch) {
            const uint8_t *frame = frames + ch * RECOMP_ADX_FRAME_BYTES;
            const int32_t scale = (int16_t)be16(frame) + 1;
            int32_t h0 = decoder->history[ch][0], h1 = decoder->history[ch][1];
            for (uint32_t i = 0u; i < RECOMP_ADX_FRAME_SAMPLES / 2u; ++i) {
                const uint8_t byte = frame[2u + i];
                const int32_t na = (int32_t)((byte >> 4) ^ 8) - 8;
                int32_t sample = na * scale + ((coef1 * h0 + coef2 * h1) >> 12);
                if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
                h1 = h0; h0 = sample;
                out[(2u * i) * channels + ch] = (int16_t)sample;

                const int32_t nb = (int32_t)((byte & 0x0f) ^ 8) - 8;
                sample = nb * scale + ((coef1 * h0 + coef2 * h1) >> 12);
                if (sample > 32767) sample = 32767; else if (sample < -32768) sample = -32768;
                h1 = h0; h0 = sample;
                out[(2u * i + 1u) * channels + ch] = (int16_t)sample;
            }
            decoder->history[ch][0] = h0;
            decoder->history[ch][1] = h1;
        }
    }
    uint32_t count = decoder->total_samples - decoder->decoded;
    if (count > RECOMP_ADX_FRAME_SAMPLES) count = RECOMP_ADX_FRAME_SAMPLES;
    decoder->decoded += count;
    return count;
}

