/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* atomic_file.h's fsync and fileno */
#endif
/* recomp_adx_encode in.wav out.adx [loop start] [loop end]: a WAV as the ADX
   the game plays, with adx_encoder.c. tools/import_soundtrack.py uses it for
   DOA4's music; loop points are in samples, end exclusive, and override the
   WAV's own smpl loop. Pass "-" as the input to read from stdin.

   recomp_adx_encode --level dB [loop start] [loop end] in out.adx: an ADX or
   WAV file (or "-" from stdin), its loudness (RMS over the whole track)
   brought to dB (dBFS), keeping its loop: the given samples as tracks.txt
   holds them, else its own header's loop (-1) or none (-2). Peaks the gain
   would push past -1 dBFS are rounded off rather than clipped. It prints the
   gain it applied. import_soundtrack.py levels every album with it so they
   play as loud as DOA2U's own music, and a loop only tracks.txt knows (a DOA4
   album ffmpeg encoded before the game was built) reaches the game through its
   ADX header this way. */
#include "adx_decoder.h"
#include "adx_encoder.h"
#include "atomic_file.h"

#include <errno.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static unsigned char *read_stdin(size_t *length)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    size_t capacity = 262144u, used = 0u;
    unsigned char *data = malloc(capacity);
    if (data == NULL) return NULL;
    bool reserved = false;
    for (;;) {
        if (used == capacity) {
            if (capacity > SIZE_MAX / 2u) { free(data); return NULL; }
            capacity *= 2u;
            unsigned char *bigger = realloc(data, capacity);
            if (bigger == NULL) { free(data); return NULL; }
            data = bigger;
        }
        const size_t n = fread(data + used, 1u, capacity - used, stdin);
        used += n;
        if (n == 0u) break;
        /* A piped RIFF WAVE states its size up front: reserve once instead of doubling. */
        if (!reserved && used >= 12u) {
            reserved = true;
            if (memcmp(data, "RIFF", 4u) == 0 && memcmp(data + 8, "WAVE", 4u) == 0) {
                const uint64_t hinted = (uint64_t)le32(data + 4) + 8u;
                if (hinted > capacity && hinted <= 512u * 1024u * 1024u) {
                    unsigned char *bigger = realloc(data, (size_t)hinted);
                    if (bigger != NULL) {
                        data = bigger;
                        capacity = (size_t)hinted;
                    }
                }
            }
        }
    }
    if (ferror(stdin) || used == 0u) {
        fprintf(stderr, "-: cannot read\n");
        free(data);
        return NULL;
    }
    *length = used;
    return data;
}

static unsigned char *read_input(const char *path, size_t *length)
{
    if (strcmp(path, "-") == 0) return read_stdin(length);
    FILE *in = fopen(path, "rb");
    if (in == NULL) { perror(path); return NULL; }
    fseek(in, 0, SEEK_END);
    const long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    unsigned char *data = size > 0 ? malloc((size_t)size) : NULL;
    if (data == NULL || fread(data, 1u, (size_t)size, in) != (size_t)size) {
        fprintf(stderr, "%s: cannot read\n", path);
        fclose(in);
        free(data);
        return NULL;
    }
    fclose(in);
    *length = (size_t)size;
    return data;
}

/* A failed or interrupted write leaves the file it replaces intact. */
static int write_file(const char *path, const unsigned char *data, size_t size)
{
    char temporary[4096];
    FILE *out = recomp_atomic_open(path, temporary, sizeof temporary);
    if (out == NULL) return 0;
    const bool written = fwrite(data, 1u, size, out) == size;
    return recomp_atomic_commit(out, temporary, path, written) ? 1 : 0;
}

static int16_t level_sample(int32_t sample, double gain, double knee)
{
    double v = (double)sample * gain;
    const double mag = fabs(v);
    if (mag > knee) v = (v < 0 ? -1.0 : 1.0) * (knee + (32767.0 - knee) * tanh((mag - knee) / (32767.0 - knee)));
    return (int16_t)lrint(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
}

static uint64_t sum_squares(const int16_t *pcm, size_t count)
{
    uint64_t sum = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const int64_t s = pcm[i];
        sum += (uint64_t)(s * s);
    }
    return sum;
}

typedef struct {
    int16_t *pcm;
    uint32_t frames, channels, rate;
    int64_t header_start, header_end;
    uint64_t sum;
} AudioInput;

static bool decode_audio_input(const char *from, AudioInput *audio)
{
    memset(audio, 0, sizeof *audio);
    audio->header_start = audio->header_end = -1;
    size_t length = 0u;
    unsigned char *data = read_input(from, &length);
    if (data == NULL) return false;
    if (length >= 12u && memcmp(data, "RIFF", 4u) == 0 && memcmp(data + 8, "WAVE", 4u) == 0) {
        audio->pcm = recomp_wav_read(data, length, &audio->frames, &audio->channels, &audio->rate,
            &audio->header_start, &audio->header_end);
        free(data);
        if (audio->pcm == NULL) { fprintf(stderr, "%s: not a mono or stereo PCM WAV\n", from); return false; }
        audio->sum = sum_squares(audio->pcm, (size_t)audio->frames * audio->channels);
        return true;
    }
    RecompAdxDecoder decoder;
    uint32_t at = length <= UINT32_MAX ? recomp_adx_open(&decoder, data, (uint32_t)length) : 0u;
    if (at == 0u) { fprintf(stderr, "%s: not an ADX file the game plays\n", from); free(data); return false; }
    const uint32_t loop = data[0x12] == 3u ? 0x18u : data[0x12] == 4u ? 0x24u : 0u;
    if (loop != 0u && loop + 0x14u <= at && be32(data + loop) != 0u) {
        audio->header_start = be32(data + loop + 4u);
        audio->header_end = be32(data + loop + 12u);
    }
    audio->channels = decoder.channels;
    audio->rate = decoder.sample_rate;
    const uint32_t block_bytes = RECOMP_ADX_FRAME_BYTES * audio->channels;
    const uint64_t file_frames = ((uint64_t)length - at) / block_bytes * RECOMP_ADX_FRAME_SAMPLES;
    const uint64_t alloc_frames = decoder.total_samples < file_frames ? (uint64_t)decoder.total_samples : file_frames;
    const uint64_t alloc_samples = (alloc_frames + RECOMP_ADX_FRAME_SAMPLES) * audio->channels;
    if (alloc_samples > SIZE_MAX / sizeof *audio->pcm) { free(data); return false; }
    audio->pcm = malloc((size_t)alloc_samples * sizeof *audio->pcm);
    if (audio->pcm == NULL) { free(data); return false; }
    while (at + block_bytes <= (uint32_t)length) {
        int16_t *dst = audio->pcm + (size_t)audio->frames * audio->channels;
        const uint32_t count = recomp_adx_decode(&decoder, data + at, dst);
        if (count == 0u) break;
        at += block_bytes;
        audio->sum += sum_squares(dst, (size_t)count * audio->channels);
        audio->frames += count;
    }
    free(data);
    return true;
}

/* Tracks' loop points in tracks.txt's terms: a start of -1 keeps the header's own
   loop, -2 (or any other negative) plays once, and samples given as >= 0 win.
   Points the caller gave (loop_given) must fit the track: one that does not is an
   error, so the album stays as it was and its row keeps the points. An own header
   loop that does not fit is dropped, as it would never trigger in the game. */
static int level(double target, int64_t loop_start, int64_t loop_end, bool loop_given,
    const char *from, const char *to)
{
    AudioInput audio;
    if (!decode_audio_input(from, &audio)) return 1;
    bool from_header = false;
    if (loop_start == -1) {
        loop_end = -1; /* -1 without a header loop is no loop, not half the caller's pair */
        if (audio.header_start >= 0) {
            loop_start = audio.header_start;
            loop_end = audio.header_end;
            from_header = true;
        }
    } else if (loop_start < 0) {
        loop_start = loop_end = -1; /* -2: no loop */
    }
    if (audio.frames == 0u || audio.sum == 0u) {
        fprintf(stderr, "%s: silent\n", from);
        free(audio.pcm);
        return 1;
    }
    const size_t total = (size_t)audio.frames * audio.channels;
    const double rms = 20.0 * log10(sqrt((double)audio.sum / (double)total) / 32768.0);
    const double gain = pow(10.0, (target - rms) / 20.0), knee = 0.891 * 32767.0; /* -1 dBFS */
    int16_t *lut = total > 65536u ? malloc(65536u * sizeof *lut) : NULL;
    if (lut != NULL) {
        for (int32_t s = -32768; s <= 32767; ++s) lut[(uint16_t)(int16_t)s] = level_sample(s, gain, knee);
        for (size_t i = 0u; i < total; ++i) audio.pcm[i] = lut[(uint16_t)audio.pcm[i]];
        free(lut);
    } else {
        for (size_t i = 0u; i < total; ++i) audio.pcm[i] = level_sample(audio.pcm[i], gain, knee);
    }
    const int64_t wanted_start = loop_start, wanted_end = loop_end;
    if (loop_start >= 0) {
        if (loop_given && !from_header &&
                (loop_start >= (int64_t)audio.frames || loop_end > (int64_t)audio.frames || loop_end <= loop_start)) {
            fprintf(stderr, "%s: its loop %lld..%lld does not fit its %u samples\n",
                from, (long long)wanted_start, (long long)wanted_end, (unsigned)audio.frames);
            free(audio.pcm);
            return 1;
        }
        if (loop_end > (int64_t)audio.frames) loop_end = audio.frames;
        if (loop_end <= loop_start) {
            fprintf(stderr, "%s: its own loop %lld..%lld does not fit its %u samples; levelled without one\n",
                from, (long long)wanted_start, (long long)wanted_end, (unsigned)audio.frames);
            loop_start = loop_end = -1;
        }
    }
    size_t size = 0u;
    unsigned char *adx = recomp_adx_encode(audio.pcm, audio.frames, audio.channels, audio.rate,
        loop_start, loop_end, &size);
    free(audio.pcm);
    const bool written = adx != NULL && write_file(to, adx, size);
    free(adx);
    if (!written) { fprintf(stderr, "%s: cannot write\n", to); return 1; }
    printf("%.1f dB -> %.1f dB (%+.1f dB)\n", rms, target, target - rms);
    return 0;
}

static int usage(const char *program)
{
    fprintf(stderr, "usage: %s in.wav out.adx [loop_start loop_end]\n"
        "       %s --level dB [loop_start loop_end] in out.adx\n", program, program);
    return 2;
}

/* Whether the arguments at [at] and [at + 1] are whole sample numbers. */
static bool loop_arguments(char **argv, int at, int64_t *start, int64_t *end)
{
    char *start_end = NULL, *end_end = NULL;
    errno = 0;
    *start = strtoll(argv[at], &start_end, 10);
    *end = strtoll(argv[at + 1], &end_end, 10);
    return *start_end == '\0' && *end_end == '\0' && errno != ERANGE;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--level") == 0) {
        if (argc != 5 && argc != 7) return usage(argv[0]);
        char *given = NULL;
        const double target = strtod(argv[2], &given);
        if (given == argv[2] || *given != '\0' || !isfinite(target)) {
            fprintf(stderr, "%s: --level wants a number of dB\n", argv[0]);
            return 2;
        }
        if (argc == 5) return level(target, -1, -1, false, argv[3], argv[4]);
        int64_t loop_start, loop_end;
        if (!loop_arguments(argv, 3, &loop_start, &loop_end)) {
            fprintf(stderr, "%s: loop points are whole samples, not %s and %s\n",
                argv[0], argv[3], argv[4]);
            return 2;
        }
        return level(target, loop_start, loop_end, true, argv[5], argv[6]);
    }
    if (argc != 3 && argc != 5) return usage(argv[0]);
    int64_t given_start = -1, given_end = -1;
    if (argc == 5 && !loop_arguments(argv, 3, &given_start, &given_end)) {
        fprintf(stderr, "%s: loop points are whole samples, not %s and %s\n", argv[0], argv[3], argv[4]);
        return 2;
    }
    size_t length = 0u;
    unsigned char *data = read_input(argv[1], &length);
    if (data == NULL) return 1;
    uint32_t frames, channels, rate;
    int64_t loop_start, loop_end;
    int16_t *pcm = recomp_wav_read(data, length, &frames, &channels, &rate, &loop_start, &loop_end);
    free(data);
    if (pcm == NULL) { fprintf(stderr, "%s: not a mono or stereo PCM WAV\n", argv[1]); return 1; }
    if (argc == 5 && (given_start < 0 || given_end <= given_start || given_end > (int64_t)frames)) {
        fprintf(stderr, "%s: its loop %lld..%lld does not fit its %u samples\n",
            argv[0], (long long)given_start, (long long)given_end, (unsigned)frames);
        free(pcm);
        return 1;
    }
    if (argc == 5) {
        loop_start = given_start;
        loop_end = given_end;
    }
    size_t size = 0u;
    unsigned char *adx = recomp_adx_encode(pcm, frames, channels, rate, loop_start, loop_end, &size);
    free(pcm);
    const bool written = adx != NULL && write_file(argv[2], adx, size);
    free(adx);
    if (!written) { fprintf(stderr, "%s: cannot write\n", argv[2]); return 1; }
    return 0;
}
