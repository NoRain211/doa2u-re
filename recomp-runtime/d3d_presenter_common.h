// SPDX-License-Identifier: GPL-3.0-or-later
/* Shared non-API presenter constants and helpers used by both the Direct3D 11
   and SDL_GPU backends (d3d_presenter_d3d11.cpp and d3d_presenter_sdl_gpu.cpp). */
#ifndef DOA2U_RECOMP_D3D_PRESENTER_COMMON_H
#define DOA2U_RECOMP_D3D_PRESENTER_COMMON_H

#include "d3d_draw_model.h"
#include "d3d_draw_shader.h"
#include "d3d_env.h"
#include "d3d_presenter.h"
#include "d3d_texture_model.h"
#include "playstation_buttons.h"
#include "texture_pack.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

constexpr uint32_t kRecompD3dTextureSlots = 4096u;
constexpr uint32_t kRecompD3dPaletteBytes = 1024u;
constexpr uint32_t kRecompD3dMaxRenderTargets = 64u;
constexpr uint32_t kRecompD3dMaxFanTriangles = 4096u;
constexpr uint32_t kRecompD3dPresentDefaultFlags = 5u;
/* Rendered pixels have no CPU copy to re-upload after texture FIFO eviction.
   Retain targets until their guest backing storage is released.
   shortcut: retain at most 64 MiB of guest target storage; add suballocation
   retirement if scene targets exhaust this budget. Host storage scales with AA/resolution. */
constexpr uint64_t kRecompD3dTargetByteLimit = 64u * 1024u * 1024u;
/* Index cap for a merged LINELIST draw (D3dCapturePacket line batching): the
   antialiased line expansion emits up to 18 vertices per line and SDL_GPU
   declines a draw past 65535, so 3640 lines (7280 indices) always fit. */
constexpr uint32_t kRecompD3dMaxAaLineIndices = 7280u;

// Default-initializes instead of zeroing; Debug builds rebind to proxy types.
template <typename T>
struct NoInitAllocator : std::allocator<T> {
    using std::allocator<T>::allocator;
    template <typename U>
    struct rebind { using other = NoInitAllocator<U>; };

    template <typename U>
    void construct(U *pointer)
    {
        ::new (static_cast<void *>(pointer)) U;
    }

    template <typename U, typename... Args>
    void construct(U *pointer, Args &&...args)
    {
        ::new (static_cast<void *>(pointer)) U(std::forward<Args>(args)...);
    }
};

#define RECOMP_FULLSCREEN_TRIANGLE_FN_HLSL \
    "void recompFullscreenTriangle(uint id, out float4 pos, out float2 uv) {\n" \
    " uv = float2((id << 1) & 2, id & 2);\n" \
    " pos = float4(uv * float2(2,-2) + float2(-1,1), 0, 1); }\n"

#define RECOMP_FULLSCREEN_TRIANGLE_VS \
    RECOMP_FULLSCREEN_TRIANGLE_FN_HLSL \
    "float4 vs_main(uint id : SV_VertexID) : SV_Position {\n" \
    " float4 pos; float2 uv; recompFullscreenTriangle(id, pos, uv); return pos; }\n"

constexpr char kRecompD3dFullscreenTriangleVsHlsl[] =
    RECOMP_FULLSCREEN_TRIANGLE_FN_HLSL
    "float4 vs(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position {\n"
    " float4 pos; recompFullscreenTriangle(id, pos, uv); return pos; }\n";

// RECOMP_UNPACED=1 skips host waits, so the game runs faster than 60 Hz.
inline bool recompD3dUnpacedRun()
{
    return recompD3dEnvFlag("RECOMP_UNPACED", false);
}

/* The display aspect: RECOMP_D3D_WIDESCREEN's shape (16:9 for 1), else 4:3.
   The game renders 4:3 or that shape anamorphic into its backbuffer; a
   netplay session takes the host's 4:3 or 16:9, and submitPresent fits it in. */
inline uint32_t recompD3dPresentClientWidth(
    bool widescreen, uint32_t aspect_w, uint32_t aspect_h, uint64_t height)
{
    return static_cast<uint32_t>(widescreen
        ? (height * aspect_w + aspect_h - 1u) / aspect_h
        : (height * 4u + 1u) / 3u);
}

/* A scaled main target renders at the display aspect, so the anamorphic guest
   width gets full horizontal detail too. Scale 1 keeps the guest size. */
inline uint32_t recompD3dMainHeight(uint32_t config_height, float scale)
{
    return static_cast<uint32_t>(config_height * scale + 0.5f);
}

inline uint32_t recompD3dMainWidth(
    uint32_t config_width, uint32_t config_height, float scale,
    bool widescreen, uint32_t aspect_w, uint32_t aspect_h)
{
    return scale == 1.0f
        ? config_width
        : recompD3dPresentClientWidth(widescreen, aspect_w, aspect_h,
            recompD3dMainHeight(config_height, scale));
}

/* Offscreen scenes with their own depth (water reflections) scale too; their samplers use
   normalized UVs. Depthless filter chains (bloom, haze) keep guest size: their taps are one
   guest texel apart, so scaling them leaves gaps between taps and a sharp halo. */
inline uint32_t recompD3dScaledSize(uint32_t guest, float scale, uint32_t max_size)
{
    return (std::min)(static_cast<uint32_t>(guest * scale + 0.5f), max_size);
}

/* A guest buffer can be refilled with another texture of the same size and
   format without being freed (item previews reuse theirs), so a hit must also
   match the texels.
   Small spans (<= 1024 B) hash every byte in 8-byte words plus tail bytes;
   shortcut: larger spans sample 128 words; hash all bytes if a missed rewrite is observed. */
inline uint64_t recompD3dTextureFingerprint(const void *bytes, size_t size)
{
    uint64_t hash = 0xcbf29ce484222325ull ^ size;
    if (bytes == nullptr || size == 0u) return hash;
    const auto *data = static_cast<const uint8_t *>(bytes);
    if (size <= 1024u) {
        size_t i = 0u;
        for (; i + 8u <= size; i += 8u) {
            uint64_t word = 0u;
            std::memcpy(&word, data + i, 8u);
            hash = (hash ^ word) * 0x100000001b3ull;
        }
        for (; i < size; ++i) {
            hash = (hash ^ data[i]) * 0x100000001b3ull;
        }
        return hash;
    }
    constexpr size_t kSamples = 128u;
    for (size_t i = 0u; i < kSamples; ++i) {
        uint64_t word = 0u;
        std::memcpy(&word, data + static_cast<uint64_t>(size - 8u) * i / (kSamples - 1u), 8u);
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    return hash;
}

/* Per-frame texture fingerprint memo shared by both D3D11 and SDL_GPU.
   Used only for non-linear standing textures between presents and memory
   invalidations (linear surfaces rewritten in place hash directly). Spans
   <= 1024 B always hash every byte directly (~15 ns in 8-byte words) so small
   dynamic textures never go stale; larger standing spans memoize in a fixed
   power-of-2 table guarded by 24 bytes (head/mid/tail) and O(1) generation
   reset on present or texture invalidation. */
struct RecompD3dFingerprintMemo {
    static constexpr size_t kSlots = 512u;
    static constexpr size_t kFullHashLimit = 1024u;

    struct Slot {
        const void *bytes = nullptr;
        size_t size = 0u;
        uint64_t head = 0u;
        uint64_t mid = 0u;
        uint64_t tail = 0u;
        uint64_t fingerprint = 0u;
        uint32_t generation = 0u;
    };

    Slot slots[kSlots]{};
    uint32_t generation = 1u;

    void clear()
    {
        if (++generation == 0u) {
            for (Slot &slot : slots) slot.generation = 0u;
            generation = 1u;
        }
    }

    uint64_t lookup(const void *bytes, size_t size)
    {
        if (bytes == nullptr || size <= kFullHashLimit) {
            return recompD3dTextureFingerprint(bytes, size);
        }
        const auto *data = static_cast<const uint8_t *>(bytes);
        uint64_t head = 0u, mid = 0u, tail = 0u;
        std::memcpy(&head, data, 8u);
        std::memcpy(&mid, data + (size - 8u) / 2u, 8u);
        std::memcpy(&tail, data + (size - 8u), 8u);
        uint64_t mix = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bytes)) * 0x9e3779b97f4a7c15ull) ^
            (static_cast<uint64_t>(size) * 0xbf58476d1ce4e5b9ull);
        mix ^= mix >> 32u;
        Slot &slot = slots[static_cast<size_t>(mix) & (kSlots - 1u)];
        if (slot.generation == generation && slot.bytes == bytes && slot.size == size &&
            slot.head == head && slot.mid == mid && slot.tail == tail) {
            return slot.fingerprint;
        }
        const uint64_t fp = recompD3dTextureFingerprint(bytes, size);
        slot = {bytes, size, head, mid, tail, fp, generation};
        return fp;
    }
};

inline bool recompD3dFrameDumpDue(uint64_t now_ms, uint64_t interval_ms, uint64_t &next_ms)
{
    if (interval_ms != 0u && now_ms < next_ms) return false;
    /* Missed captures are skipped, never replayed in a catch-up burst. */
    next_ms = now_ms + interval_ms;
    return true;
}

/* How many dumps a run takes: RECOMP_D3D_FRAME_DUMP_COUNT, default 1. */
inline unsigned recompD3dFrameDumpCount()
{
    const char *text = std::getenv("RECOMP_D3D_FRAME_DUMP_COUNT");
    const unsigned count = (text != nullptr && text[0] != '\0')
        ? static_cast<unsigned>(std::strtoul(text, nullptr, 10)) : 1u;
    return count == 0u ? 1u : count;
}

/* RECOMP_D3D_FRAME_DUMP names the BMP path; AT and COUNT select presents.
   INTERVAL_MS optionally spaces captures in host time. Empty strings count as unset. */
inline const char *recompD3dFrameDumpPath(
    uint32_t present_count, uint64_t now_ms,
    unsigned &frame_dump_count, uint64_t &next_frame_dump_ms,
    char (&burst)[1024], uint64_t *interval_out = nullptr)
{
    const char *path = std::getenv("RECOMP_D3D_FRAME_DUMP");
    if (path == nullptr || path[0] == '\0') return nullptr;
    const unsigned count = recompD3dFrameDumpCount();
    if (frame_dump_count >= count) return nullptr;
    const char *at_text = std::getenv("RECOMP_D3D_FRAME_DUMP_AT");
    const unsigned at = (at_text != nullptr && at_text[0] != '\0')
        ? static_cast<unsigned>(std::strtoul(at_text, nullptr, 10)) : 1u;
    if (present_count < at) return nullptr;
    const char *interval_text = std::getenv("RECOMP_D3D_FRAME_DUMP_INTERVAL_MS");
    const uint64_t interval_ms = (interval_text != nullptr && interval_text[0] != '\0')
        ? static_cast<uint64_t>(std::strtoul(interval_text, nullptr, 10)) : 0u;
    if (!recompD3dFrameDumpDue(now_ms, interval_ms, next_frame_dump_ms)) return nullptr;
    if (interval_out != nullptr) *interval_out = interval_ms;
    const unsigned dump_index = frame_dump_count++;
    /* One name per frame in a burst; the single-dump case keeps the exact
       path it always used so existing gates and receipts still match. */
    if (count > 1u) {
        std::snprintf(burst, sizeof burst, "%s.%03u.bmp", path, dump_index);
        return burst;
    }
    return path;
}

/* Writes BGRA rows (top row first) as a bottom-up 24-bit BMP. */
inline bool recompD3dWriteBmp(
    const char *path, const uint8_t *pixels, uint32_t width, uint32_t height, size_t row_pitch)
{
    const uint32_t row_bytes = width * 3u;
    const uint32_t padded = (row_bytes + 3u) & ~3u;
    const uint32_t image_bytes = padded * height;
    FILE *file = std::fopen(path, "wb");
    if (file == nullptr) return false;
    uint8_t header[54]{};
    const uint32_t total = 54u + image_bytes, offset = 54u, info_size = 40u;
    const uint16_t planes = 1u, bpp = 24u;
    header[0] = 'B';
    header[1] = 'M';
    std::memcpy(header + 2, &total, 4);
    std::memcpy(header + 10, &offset, 4);
    std::memcpy(header + 14, &info_size, 4);
    std::memcpy(header + 18, &width, 4);
    std::memcpy(header + 22, &height, 4);
    std::memcpy(header + 26, &planes, 2);
    std::memcpy(header + 28, &bpp, 2);
    std::memcpy(header + 34, &image_bytes, 4);
    bool ok = std::fwrite(header, 1, sizeof header, file) == sizeof header;
    std::vector<uint8_t> row(padded, 0u);
    for (uint32_t y = 0u; ok && y < height; ++y) {
        const uint8_t *source = pixels + static_cast<size_t>(height - 1u - y) * row_pitch;
        for (uint32_t x = 0u; x < width; ++x) std::memcpy(&row[x * 3u], source + x * 4u, 3u);
        ok = std::fwrite(row.data(), 1, padded, file) == padded;
    }
    if (std::fclose(file) != 0) ok = false;
    return ok;
}

/* The part of recompD3dValidateDrawCommon that reads a draw's geometry, which
   a draw resolved in an earlier draw's state (the SDL_GPU draw cache) still needs. */
inline RecompD3dPresenterError recompD3dValidateDrawGeometry(const RecompD3dPresenterDrawCommand &draw)
{
    return draw.vertex_bytes == nullptr || draw.index_bytes == nullptr || draw.vertex_stride == 0u ||
            draw.vertex_count == 0u || draw.index_count == 0u
        ? RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND : RECOMP_D3D_PRESENTER_OK;
}

inline RecompD3dPresenterError recompD3dValidateDrawCommon(
    const RecompD3dPresenterDrawCommand &draw,
    float mip_bias_min, float mip_bias_max,
    RecompD3dVertexLayout &layout)
{
    const RecompD3dPresenterError geometry = recompD3dValidateDrawGeometry(draw);
    if (geometry != RECOMP_D3D_PRESENTER_OK) return geometry;
    const bool screen_offset = draw.screen_space_offset[0] != 0.0f || draw.screen_space_offset[1] != 0.0f;
    const bool geometry_line = recomp_d3d_draw_geometry_line(draw);
    // shortcut: programmable offsets are unsupported, add their viewport contract when needed.
    if ((draw.program_count != 0u &&
            (draw.program == nullptr || draw.program_count > RECOMP_D3D_BOOT_PROGRAM_TOKENS)) ||
        (draw.texture_factor_color_scale != 0u && draw.texture_factor_color_scale != 2u &&
         draw.texture_factor_color_scale != 4u) ||
        !std::isfinite(draw.line_width) || draw.line_width < 0.0f ||
        (geometry_line && (draw.fvf != 0x42u || draw.program_count || draw.primitive_type != 2u ||
            draw.has_texture || draw.directional.enabled)) ||
        static_cast<unsigned>(draw.cull_mode) > RECOMP_D3D_CULL_COUNTER_CLOCKWISE ||
        !std::isfinite(draw.slope_scaled_depth_bias) ||
        !std::isfinite(draw.screen_space_offset[0]) || !std::isfinite(draw.screen_space_offset[1]) ||
        (screen_offset && draw.program_count) ||
        !std::isfinite(draw.mip_lod_bias) ||
        draw.mip_lod_bias < mip_bias_min || draw.mip_lod_bias > mip_bias_max ||
        !std::isfinite(draw.reflection_mip_lod_bias) ||
        draw.reflection_mip_lod_bias < mip_bias_min || draw.reflection_mip_lod_bias > mip_bias_max) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }

    if (!recomp_d3d_fvf_layout(draw.fvf, &layout) ||
        layout.stride > draw.vertex_stride ||
        (!layout.pretransformed && !draw.has_transform && !draw.program_count) ||
        (draw.blend_weight_count != 0u && layout.blend_weight_count != draw.blend_weight_count)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

/* Validates a synchronous raster coverage probe (d3d_backend_draw_coverage)
   for both presenters before target binding or GPU query execution. */
inline RecompD3dPresenterError recompD3dValidateCoverageDraw(
    const RecompD3dPresenterDrawCommand &draw,
    RecompD3dVertexLayout &layout)
{
    if (draw.program_count != 0u || !recomp_d3d_fvf_layout(draw.fvf, &layout) ||
        layout.pretransformed || draw.primitive_type < 5u || draw.primitive_type > 7u ||
        !draw.has_transform || draw.blend_weight_count > 3u ||
        (draw.blend_weight_count != 0u && draw.blend_weight_count != layout.blend_weight_count)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.vertex_bytes == nullptr || draw.index_bytes == nullptr ||
        draw.vertex_count == 0u || draw.vertex_count > 65536u || draw.index_count < 3u ||
        // Match capture span limits and keep the upload ring's fourfold growth safe.
        static_cast<uint64_t>(draw.index_count) * sizeof(uint16_t) > 64u * 1024u * 1024u ||
        draw.vertex_stride < layout.stride ||
        static_cast<uint64_t>(draw.vertex_stride) * draw.vertex_count > 64u * 1024u * 1024u ||
        draw.triangle_count != recomp_d3d_draw_triangle_count(draw.primitive_type, draw.index_count)) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    const auto *indices = static_cast<const uint16_t *>(draw.index_bytes);
    for (uint32_t i = 0u; i < draw.index_count; ++i) {
        const uint16_t index = indices[i];
        if (index >= draw.vertex_count) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        const auto *vertex = static_cast<const uint8_t *>(draw.vertex_bytes) +
            static_cast<size_t>(index) * draw.vertex_stride;
        for (uint32_t j = 0u; j < 3u + draw.blend_weight_count; ++j) {
            float value;
            std::memcpy(&value, vertex + j * sizeof value, sizeof value);
            if (!std::isfinite(value)) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        }
    }
    for (uint32_t i = 0u; i <= draw.blend_weight_count; ++i) {
        const float *matrix = i == 0u ? draw.transform : draw.blend_transforms[i - 1u];
        for (uint32_t j = 0u; j < 16u; ++j) {
            if (!std::isfinite(matrix[j])) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        }
    }
    for (float value : draw.viewport) {
        if (!std::isfinite(value)) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (draw.viewport[2] < 0.0f || (draw.viewport[2] > 0.0f &&
        (draw.viewport[3] <= 0.0f || draw.viewport[4] < 0.0f || draw.viewport[5] > 1.0f ||
         draw.viewport[4] > draw.viewport[5]))) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (!std::isfinite(draw.screen_space_offset[0]) || !std::isfinite(draw.screen_space_offset[1]) ||
        static_cast<unsigned>(draw.cull_mode) > RECOMP_D3D_CULL_COUNTER_CLOCKWISE) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

inline bool recompD3dExpandFanIndices(
    const uint16_t *source, uint32_t index_count, uint32_t triangle_count, uint16_t *dest)
{
    if (triangle_count > kRecompD3dMaxFanTriangles || triangle_count + 2u > index_count) return false;
    for (uint32_t i = 0u; i < triangle_count; ++i) {
        dest[i * 3u + 0u] = source[0];
        dest[i * 3u + 1u] = source[i + 1u];
        dest[i * 3u + 2u] = source[i + 2u];
    }
    return true;
}

/* One host blend constant, so constant alpha replicates A.
   shortcut: mixing constant color and constant alpha in one draw is
   unsupported; split the factor if a game uses both. */
inline void recompD3dBlendConstant(const RecompD3dBlendState &blend, float out[4])
{
    const uint32_t color = blend.constant_color;
    const float alpha = ((color >> 24u) & 255u) / 255.0f;
    const auto alpha_factor = [](RecompD3dBlendFactor factor) {
        return factor == RECOMP_D3D_BLEND_CONSTANT_ALPHA ||
            factor == RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA;
    };
    const bool constant_alpha = alpha_factor(blend.src_factor) || alpha_factor(blend.dst_factor);
    out[0] = constant_alpha ? alpha : ((color >> 16u) & 255u) / 255.0f;
    out[1] = constant_alpha ? alpha : ((color >> 8u) & 255u) / 255.0f;
    out[2] = constant_alpha ? alpha : (color & 255u) / 255.0f;
    out[3] = alpha;
}

/* Draw-time tally of the formats a draw actually sampled, keyed by format
   byte, plus how many draws wanted a texture and got none. */
struct RecompD3dDrawTextureTally {
    uint32_t textured[256];
    uint32_t rejected[256];
    uint32_t untextured;
};
using recompD3dDrawTextureTally = RecompD3dDrawTextureTally;

inline void recompD3dCountDrawTexture(
    RecompD3dDrawTextureTally &tally,
    const RecompD3dPresenterDrawCommand &draw,
    bool sampled)
{
    if (!draw.has_texture) {
        ++tally.untextured;
        return;
    }
    if (sampled) {
        ++tally.textured[draw.texture.format_byte & 0xffu];
    } else {
        ++tally.rejected[draw.texture.format_byte & 0xffu];
    }
}

inline void recompD3dReportDrawTextures(
    const RecompD3dDrawTextureTally &tally, uint32_t cached_count)
{
    for (uint32_t format = 0u; format < 256u; ++format) {
        const uint32_t sampled = tally.textured[format];
        const uint32_t rejected = tally.rejected[format];
        if (sampled == 0u && rejected == 0u) continue;
        std::fprintf(stderr,
            "recomp d3d presenter: draw texture fmt=0x%02x sampled=%u rejected=%u\n",
            format, sampled, rejected);
    }
    std::fprintf(stderr,
        "recomp d3d presenter: draw texture untextured=%u cached=%u\n",
        tally.untextured, cached_count);
}

inline bool recompD3dIsSwizzledTextureFormat(uint32_t format_byte)
{
    return format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 ||
        format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8 || format_byte == 0x28u;
}

struct RecompD3dTextureSample {
    RecompD3dTextureDesc desc{};
    const void *bytes = nullptr;
    uint32_t byte_count = 0u;
    const void *palette_bytes = nullptr;
    uint32_t palette_byte_count = 0u;
    bool bump_env = false;
    bool pretransformed = false;
    bool is_backbuffer = false;
    bool is_front_buffer = false;
};

inline RecompD3dTextureSample recompD3dPrimaryTextureSample(
    const RecompD3dPresenterDrawCommand &draw, bool pretransformed)
{
    RecompD3dTextureSample sample{};
    sample.desc = draw.texture;
    sample.bytes = draw.texture_bytes;
    sample.byte_count = draw.texture_byte_count;
    sample.palette_bytes = draw.palette_bytes;
    sample.palette_byte_count = draw.palette_byte_count;
    sample.bump_env = draw.bump_env;
    sample.pretransformed = pretransformed;
    sample.is_backbuffer = draw.texture_is_backbuffer;
    sample.is_front_buffer = draw.texture_is_front_buffer;
    return sample;
}

struct RecompD3dTextureLookupInfo {
    bool volume = false;
    bool palettized = false;
    bool linear_bgra = false;
    bool compressed = false;
    uint32_t levels = 1u;
};

inline bool recompD3dPrepareTextureLookup(
    const RecompD3dTextureSample &sample,
    uint32_t max_2d_size, uint32_t max_volume_size,
    RecompD3dTextureLookupInfo &info)
{
    const RecompD3dTextureDesc &desc = sample.desc;
    info.volume = desc.volume_depth != 0u;
    if (info.volume && (desc.linear || desc.depth || desc.format_byte != 6u ||
        desc.bits_per_pixel != 32u || desc.mip_levels > 1u ||
        desc.width == 0u || desc.height == 0u ||
        desc.width > max_volume_size || desc.height > max_volume_size ||
        desc.volume_depth > max_volume_size ||
        static_cast<uint64_t>(desc.width) * desc.height * desc.volume_depth * 4u > sample.byte_count)) {
        return false;
    }
    // Only the bump pass reads 0x28, with COLORSIGN; its unsigned uses stay unsampled.
    if (desc.format_byte == 0x28u && !sample.bump_env) return false;
    info.palettized = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8;
    info.linear_bgra = desc.format_byte == 0x12u;
    info.compressed = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ||
        desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 ||
        desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5;
    info.levels = info.compressed && desc.mip_levels ? desc.mip_levels : 1u;
    if (info.compressed) {
        const uint32_t span = recomp_d3d_texture_compressed_mip_span(&desc);
        if (span == 0u || span > sample.byte_count ||
            desc.width > max_2d_size || desc.height > max_2d_size) return false;
    }
    /* Uncompressed levels sit in one guest span, each swizzled on its own. Keep
       them all when that span holds the chain; otherwise sample level 0 alone. */
    if (!info.compressed && !info.volume && !info.linear_bgra && desc.mip_levels > 1u &&
        (info.palettized || recompD3dIsSwizzledTextureFormat(desc.format_byte))) {
        const uint32_t span = recomp_d3d_texture_uncompressed_mip_span(&desc);
        if (span != 0u && span <= sample.byte_count) info.levels = desc.mip_levels;
    }
    return true;
}

inline bool recompD3dValidateLinearBgra(
    const RecompD3dTextureDesc &desc, const void *bytes, uint32_t byte_count, uint32_t max_2d_size)
{
    return desc.linear && !desc.depth && desc.bits_per_pixel == 32u &&
        desc.width != 0u && desc.height != 0u &&
        desc.width <= max_2d_size && desc.height <= max_2d_size &&
        desc.pitch >= desc.width * 4u && bytes != nullptr &&
        static_cast<uint64_t>(desc.height - 1u) * desc.pitch + desc.width * 4u <= byte_count;
}

/* The key is only worth hashing when a pack can change the result. */
inline uint64_t recompD3dTexturePackKey(
    const RecompD3dTextureSample &sample, const RecompD3dTextureLookupInfo &info)
{
    const RecompD3dTextureDesc &desc = sample.desc;
    if (!(recomp_texture_pack_replacing() || recomp_texture_pack_dumping() ||
          recomp_playstation_buttons_replacing()) ||
        info.volume || desc.linear || desc.depth || desc.render_target ||
        (info.palettized && sample.palette_bytes == nullptr)) {
        return 0u;
    }
    const uint32_t level0 = recomp_texture_pack_level0_bytes(desc.format_byte, desc.width, desc.height);
    if (level0 == 0u || level0 > sample.byte_count) return 0u;
    return recomp_texture_pack_key(desc.format_byte, desc.width, desc.height,
        sample.bytes, level0, info.palettized ? sample.palette_bytes : nullptr);
}

inline bool recompD3dUnswizzleVolumeRgba(
    const void *source, const RecompD3dTextureDesc &desc, std::vector<uint8_t> &out)
{
    out.resize(static_cast<size_t>(desc.width) * desc.height * desc.volume_depth * 4u);
    if (!recomp_d3d_texture_unswizzle_volume(static_cast<const uint8_t *>(source),
            out.data(), desc.width, desc.height, desc.volume_depth, 4u)) return false;
    /* RGBA8 is supported for native 3D textures; guest words are BGRA. */
    for (size_t i = 0u; i < out.size(); i += 4u) std::swap(out[i], out[i + 2u]);
    return true;
}

inline void recompD3dReportPlayStationButtonFailure(uint64_t pack_key)
{
    static unsigned reported;
    if (reported < 32u) {
        ++reported;
        std::fprintf(stderr, "recomp d3d presenter: PlayStation button art %016llx did not upload\n",
            static_cast<unsigned long long>(pack_key));
    }
}

/* Resolves and validates the secondary textures (mask, reflection, bump, projected stages)
   and post-lookup filter requirements shared by both presenters. */
template <typename TextureHandle, typename LookupFn, typename RetainPrimaryFn, typename RetainMaskFn>
RecompD3dPresenterError recompD3dResolveDrawTextures(
    const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout,
    LookupFn &&lookup,
    RetainPrimaryFn &&retain_primary,
    RetainMaskFn &&retain_mask,
    TextureHandle &texture,
    TextureHandle &mask,
    TextureHandle &bump)
{
    texture = draw.has_texture ? lookup(recompD3dPrimaryTextureSample(draw, layout.pretransformed)) : nullptr;
    mask = nullptr;
    bump = nullptr;
    const bool has_second = draw.has_alpha_mask || draw.has_reflection ||
        draw.program_alpha_mask || draw.distortion || draw.stage1_alpha_mask ||
        draw.bump_env || draw.projected_stage_count != 0u;
    if (has_second && texture != nullptr) retain_primary(texture);

    const auto lookupSecondary = [&](const RecompD3dTextureDesc &desc, const void *bytes,
                                     uint32_t count, bool bump_env = false) {
        RecompD3dTextureSample sub{};
        sub.desc = desc;
        sub.bytes = bytes;
        sub.byte_count = count;
        sub.bump_env = bump_env;
        return lookup(sub);
    };

    if (draw.has_alpha_mask) {
        if (layout.texcoord_count != 2u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dTextureSample sub{};
        sub.desc = draw.alpha_mask;
        sub.bytes = draw.alpha_mask_bytes;
        sub.byte_count = draw.alpha_mask_byte_count;
        sub.palette_bytes = draw.alpha_mask_palette;
        sub.palette_byte_count = draw.alpha_mask_palette_byte_count;
        mask = lookup(sub);
        if (mask == nullptr || texture == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.has_reflection || draw.program_alpha_mask) {
        if (draw.has_alpha_mask || draw.four_tap_filter || layout.pretransformed ||
            (draw.has_reflection && draw.program_alpha_mask) ||
            (draw.program_alpha_mask && layout.normal_offset == RECOMP_D3D_FVF_ABSENT) ||
            layout.texcoord_count == 0u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        mask = lookupSecondary(draw.reflection_texture, draw.reflection_bytes, draw.reflection_byte_count);
        if (mask == nullptr || texture == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.distortion) {
        if (draw.has_alpha_mask || draw.has_reflection || draw.program_alpha_mask ||
            draw.four_tap_filter || layout.texcoord_count != 4u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        mask = lookupSecondary(draw.reflection_texture, draw.reflection_bytes, draw.reflection_byte_count);
        if (mask == nullptr || texture == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.stage1_alpha_mask) {
        if (draw.has_alpha_mask || draw.has_reflection || draw.program_count || draw.distortion ||
            draw.four_tap_filter || (draw.stage1_kill_only || draw.stage1_mask_transform
                ? layout.texcoord_count == 0u : layout.texcoord_count != 2u)) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        mask = lookupSecondary(draw.reflection_texture, draw.reflection_bytes, draw.reflection_byte_count);
        if (mask == nullptr || texture == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.reflection_stage2) {
        if (!draw.has_reflection || draw.program_count || draw.bump_env || draw.distortion ||
            draw.reflection_premultiplied || draw.reflection_skip_diffuse) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        if (mask != nullptr) retain_mask(mask);
        bump = lookupSecondary(draw.reflection_stage2_texture, draw.reflection_stage2_bytes,
            draw.reflection_stage2_byte_count);
        if (bump == nullptr || mask == nullptr || texture == nullptr) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    if (draw.projected_stage_count != 0u) {
        if (!draw.texgen_projected || draw.projected_stage_count > 3u || texture == nullptr ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count || draw.distortion ||
            draw.stage1_alpha_mask || draw.bump_env || draw.reflection_stage2) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        bool slots[3]{};
        for (uint32_t i = 0u; i < draw.projected_stage_count; ++i) {
            if (draw.projected_slots[i] >= 0 && draw.projected_slots[i] < 3) slots[draw.projected_slots[i]] = true;
        }
        if (slots[1]) {
            mask = lookupSecondary(draw.reflection_texture, draw.reflection_bytes, draw.reflection_byte_count);
            if (mask == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        if (slots[2]) {
            if (mask != nullptr) retain_mask(mask);
            bump = lookupSecondary(draw.reflection_stage2_texture, draw.reflection_stage2_bytes,
                draw.reflection_stage2_byte_count);
            if (bump == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    if (draw.bump_env) {
        if (!draw.program_count || draw.has_alpha_mask || draw.has_reflection || draw.program_alpha_mask ||
            draw.distortion || draw.stage1_alpha_mask || draw.four_tap_filter || draw.bright_pass) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        mask = lookupSecondary(draw.reflection_texture, draw.reflection_bytes, draw.reflection_byte_count);
        if (mask != nullptr) retain_mask(mask);
        bump = lookupSecondary(draw.alpha_mask, draw.alpha_mask_bytes, draw.alpha_mask_byte_count, true);
        if (bump == nullptr || mask == nullptr || texture == nullptr) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    if (draw.four_tap_filter && (texture == nullptr ||
            !std::isfinite(draw.four_tap_scale) || !std::isfinite(draw.four_tap_sum_scale))) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.bright_pass && (texture == nullptr || draw.four_tap_filter ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count ||
            layout.texcoord_count != 1u || draw.texture.width == 0u || draw.texture.height == 0u)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.luminance_tint && (texture == nullptr || draw.four_tap_filter || draw.bright_pass ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count || layout.texcoord_count != 1u)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

inline void recompD3dLogDraw(
    uint32_t present_count, unsigned &draw_log_index,
    const RecompD3dPresenterDrawCommand &d,
    RecompD3dPresenterError result, double us)
{
    const auto describe = [](bool on, const RecompD3dTextureDesc &t, char (&out)[48]) {
        if (on) std::snprintf(out, sizeof out, "%02x:%ux%u@%08x%s", t.format_byte,
            t.width, t.height, t.data, t.render_target ? "rt" : "");
    };
    char tex[48] = "-", mask[48] = "-", refl[48] = "-", refl2[48] = "-", target[48] = "back";
    describe(d.has_texture, d.texture, tex);
    describe(d.has_alpha_mask, d.alpha_mask, mask);
    describe(d.has_reflection || d.bump_env || d.bump_water || d.distortion, d.reflection_texture, refl);
    describe(d.reflection_stage2, d.reflection_stage2_texture, refl2);
    describe(d.target.offscreen, d.target.color, target);
    const struct { bool on; const char *name; } features[] = {
        {d.directional.enabled, "light"}, {d.blend_weight_count != 0u, "skin"},
        {d.texgen_reflection, "texgen"}, {d.texgen_projected, "proj"},
        {d.texture_transform_uv, "uvxf"}, {d.reflection_mesh_uv, "reflmesh"},
        {d.distortion, "distort"}, {d.bump_env, "bump"}, {d.bump_water, "water"},
        {d.four_tap_filter, "4tap"}, {d.bright_pass, "bright"}, {d.luminance_tint, "lumtint"},
        {d.alpha_kill, "akill"}, {d.stage1_alpha_mask, "s1mask"},
        {d.texture_is_backbuffer, "fromback"}, {d.texture_is_front_buffer, "fromfront"},
        {d.has_scissor, "scissor"}, {d.target.no_depth, "nodepth"}};
    char flags[192] = "";
    size_t used = 0u;
    for (const auto &feature : features) {
        if (!feature.on || used + 1u >= sizeof flags) continue;
        const int wrote = std::snprintf(
            flags + used, sizeof flags - used, "%s%s", used != 0u ? "," : "", feature.name);
        if (wrote < 0) break;
        const size_t remaining = sizeof flags - 1u - used;
        used += static_cast<size_t>(wrote) < remaining ? static_cast<size_t>(wrote) : remaining;
    }
    std::fprintf(stderr,
        "recomp draw: present=%u n=%u us=%.1f err=%d prim=%u idx=%u tri=%u vtx=%u stride=%u "
        "fvf=%08x prog=%u tex=%s mask=%s refl=%s refl2=%s target=%s blend=%d:%d/%d/%d "
        "depth=%d%d:%d atest=%d:%d:%u cull=%d vp=%g,%g,%g,%g flags=%s\n",
        present_count + 1u, draw_log_index, us, static_cast<int>(result),
        d.primitive_type, d.index_count, d.triangle_count, d.vertex_count, d.vertex_stride,
        d.fvf, d.program_count, tex, mask, refl, refl2, target,
        d.blend.blend_enable ? 1 : 0, static_cast<int>(d.blend.src_factor),
        static_cast<int>(d.blend.dst_factor), static_cast<int>(d.blend.op),
        d.depth.depth_test_enable ? 1 : 0, d.depth.depth_write_enable ? 1 : 0,
        static_cast<int>(d.depth.depth_func), d.depth.alpha_test_enable ? 1 : 0,
        static_cast<int>(d.depth.alpha_func), d.depth.alpha_ref, static_cast<int>(d.cull_mode),
        d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3], flags[0] ? flags : "-");
    ++draw_log_index;
}

#endif
