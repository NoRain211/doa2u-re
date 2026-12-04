/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "screenshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <wchar.h>
#include <windows.h>
#endif

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "screenshot test failed: %s\n", what);
        ++failures;
    }
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Reference bit-by-bit PNG CRC-32 (no lookup table, independent of screenshot.c). */
static uint32_t reference_crc32(const uint8_t *bytes, size_t length)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0u ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Reference per-byte Adler-32 (no deferred modulo, independent of screenshot.c). */
static uint32_t reference_adler32(const uint8_t *bytes, size_t length)
{
    uint32_t s1 = 1u, s2 = 0u;
    for (size_t i = 0u; i < length; ++i) {
        s1 = (s1 + bytes[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

static void verify_png_file(const char *path, const uint8_t *bgra,
    uint32_t width, uint32_t height, uint32_t pitch)
{
    FILE *file = fopen(path, "rb");
    check(file != NULL, "PNG file opens for verification");
    if (file == NULL) return;

    fseek(file, 0, SEEK_END);
    const long file_size = ftell(file);
    fseek(file, 0, SEEK_SET);
    check(file_size >= 33, "PNG file holds header and chunks");
    if (file_size < 33) {
        fclose(file);
        return;
    }

    uint8_t *data = (uint8_t *)malloc((size_t)file_size);
    check(data != NULL, "PNG buffer allocates");
    if (data == NULL) {
        fclose(file);
        return;
    }
    if (fread(data, 1, (size_t)file_size, file) != (size_t)file_size) {
        check(false, "PNG file reads in full");
        fclose(file);
        free(data);
        return;
    }
    check(true, "PNG file reads in full");
    fclose(file);

    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    check(memcmp(data, signature, 8) == 0, "the file starts with the PNG signature");

    uint8_t *idat = (uint8_t *)malloc((size_t)file_size);
    size_t idat_len = 0u;
    check(idat != NULL, "IDAT buffer allocates");

    size_t pos = 8u;
    size_t chunk_index = 0u;
    bool saw_ihdr = false, saw_iend = false;
    while (pos + 12u <= (size_t)file_size && idat != NULL) {
        const uint32_t len = get_be32(data + pos);
        const uint8_t *type = data + pos + 4u;
        if ((size_t)len > (size_t)file_size - pos - 12u) {
            check(false, "chunk length stays within file");
            break;
        }
        const uint8_t *payload = data + pos + 8u;
        const uint32_t stored_crc = get_be32(payload + len);
        const uint32_t expected_crc = reference_crc32(type, 4u + (size_t)len);
        check(stored_crc == expected_crc, "chunk CRC-32 matches reference");

        if (chunk_index == 0u) {
            check(memcmp(type, "IHDR", 4) == 0 && len == 13u, "IHDR chunk comes first with length 13");
            if (len == 13u) {
                check(get_be32(payload) == width, "IHDR width matches");
                check(get_be32(payload + 4) == height, "IHDR height matches");
                check(payload[8] == 8u && payload[9] == 2u, "IHDR is 8-bit RGB");
                check(payload[10] == 0u && payload[11] == 0u && payload[12] == 0u,
                    "IHDR compression/filter/interlace are zero");
                saw_ihdr = true;
            }
        } else if (memcmp(type, "IDAT", 4) == 0) {
            memcpy(idat + idat_len, payload, len);
            idat_len += len;
        } else if (memcmp(type, "IEND", 4) == 0) {
            check(len == 0u, "IEND length is zero");
            saw_iend = true;
            pos += 12u;
            break;
        }
        pos += 12u + (size_t)len;
        ++chunk_index;
    }
    check(saw_ihdr && saw_iend && pos == (size_t)file_size, "PNG ends cleanly at IEND");

    const size_t row_bytes = 1u + (size_t)width * 3u;
    const size_t expected_raw = row_bytes * height;
    uint8_t *raw = (uint8_t *)malloc(expected_raw);
    check(raw != NULL, "raw scanline buffer allocates");
    if (idat != NULL && raw != NULL && idat_len >= 6u) {
        const uint8_t cmf = idat[0], flg = idat[1];
        check(cmf == 0x78u && (((uint32_t)cmf * 256u + flg) % 31u) == 0u && (flg & 0x20u) == 0u,
            "zlib header is valid deflate without preset dictionary");

        size_t zpos = 2u, out_len = 0u, block_count = 0u;
        bool saw_final = false;
        while (zpos + 5u <= idat_len - 4u) {
            const uint8_t hdr = idat[zpos++];
            const bool is_final = (hdr & 1u) != 0u;
            const uint8_t btype = (uint8_t)((hdr >> 1) & 3u);
            check(btype == 0u && (hdr >> 3) == 0u, "zlib block is stored uncompressed");
            const uint16_t blen = get_le16(idat + zpos);
            const uint16_t bnlen = get_le16(idat + zpos + 2u);
            zpos += 4u;
            check((uint16_t)(blen ^ bnlen) == 0xFFFFu, "stored block NLEN complements LEN");
            check(zpos + blen <= idat_len - 4u && out_len + blen <= expected_raw,
                "stored block fits within IDAT and expected raw size");
            if (zpos + blen > idat_len - 4u || out_len + blen > expected_raw) break;
            memcpy(raw + out_len, idat + zpos, blen);
            zpos += blen;
            out_len += blen;
            ++block_count;
            if (is_final) {
                saw_final = true;
                break;
            }
        }
        check(saw_final && zpos == idat_len - 4u, "zlib stream ends cleanly before Adler-32");
        check(out_len == expected_raw, "decoded raw payload length matches scanlines");
        if (expected_raw > 65535u) {
            check(block_count > 1u, "large PNG exercises multi-stored-block zlib boundary");
        }
        const uint32_t stored_adler = get_be32(idat + idat_len - 4u);
        const uint32_t expected_adler = reference_adler32(raw, out_len);
        check(stored_adler == expected_adler, "zlib Adler-32 matches reference");

        bool pixels_ok = (out_len == expected_raw);
        for (uint32_t y = 0u; pixels_ok && y < height; ++y) {
            const uint8_t *row = raw + (size_t)y * row_bytes;
            const uint8_t *src = bgra + (size_t)y * pitch;
            if (row[0] != 0u) pixels_ok = false;
            for (uint32_t x = 0u; pixels_ok && x < width; ++x) {
                if (row[1u + x * 3u] != src[x * 4u + 2u] ||
                    row[2u + x * 3u] != src[x * 4u + 1u] ||
                    row[3u + x * 3u] != src[x * 4u]) {
                    pixels_ok = false;
                }
            }
        }
        check(pixels_ok, "decoded RGB scanlines match source BGRA pixels");
    }

    free(raw);
    free(idat);
    free(data);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "screenshot_test.png";
    enum { W = 300, H = 250, PITCH = W * 4 + 8 };
    static uint8_t bgra[H * PITCH];
    for (unsigned y = 0; y < H; ++y) {
        for (unsigned x = 0; x < W; ++x) {
            uint8_t *p = bgra + y * PITCH + x * 4;
            p[0] = (uint8_t)x; p[1] = (uint8_t)y; p[2] = 200; p[3] = 255;
        }
    }

    check(!recomp_screenshot_take_request(), "no request at first");
    recomp_screenshot_request();
    check(recomp_screenshot_take_request(), "a request is taken");
    check(!recomp_screenshot_take_request(), "a request is taken once");

    check(!recomp_screenshot_write_png(path, bgra, W, H, W * 3), "a pitch shorter than a row is refused");
    remove(path);
    check(recomp_screenshot_write_png(path, bgra, W, H, PITCH), "a PNG is written");
    check(!recomp_screenshot_write_png(path, bgra, 1, 1, 4), "an existing file is kept");
    verify_png_file(path, bgra, W, H, PITCH);
    if (argc <= 1) remove(path);

    /* Worst-case 0xFF pixels across multiple stored blocks (> 65,535 raw bytes)
       stress deferred-modulo Adler-32 (NMAX=5552) and CRC-32 across boundaries. */
    {
        enum { MW = 200, MH = 120, MPITCH = MW * 4 };
        static uint8_t max_bgra[MH * MPITCH];
        memset(max_bgra, 0xFF, sizeof max_bgra);
        const char *max_path = "screenshot_test_multiblock.png";
        remove(max_path);
        check(recomp_screenshot_write_png(max_path, max_bgra, MW, MH, MPITCH),
            "all-0xFF multi-block PNG is written");
        verify_png_file(max_path, max_bgra, MW, MH, MPITCH);
        remove(max_path);
    }

#ifdef _WIN32
    /* A folder outside the ANSI code page, as a non-English user name gives. */
    static const wchar_t folder[] = L"screenshot_test_\u00e9\u4e16";
    _wputenv_s(L"RECOMP_SCREENSHOT_DIR", folder);
    char shot[1200] = {0};
    wchar_t wide[1200] = {0};
    check(recomp_screenshot_path(shot, sizeof shot), "a path under a Unicode folder");
    check(recomp_screenshot_write_png(shot, bgra, W, H, PITCH), "a PNG under a Unicode folder");
    MultiByteToWideChar(CP_UTF8, 0, shot, -1, wide, 1200);
    check(wcsstr(wide, folder) == wide, "the path is the folder's, in UTF-8");
    FILE *unicode = _wfopen(wide, L"rb");
    check(unicode != NULL, "the PNG is under the Unicode folder");
    if (unicode != NULL) fclose(unicode);
    _wremove(wide);
    _wrmdir(folder);
    _wputenv_s(L"RECOMP_SCREENSHOT_DIR", L"");
#endif

    if (failures == 0) printf("screenshot test passed\n");
    return failures == 0 ? 0 : 1;
}
