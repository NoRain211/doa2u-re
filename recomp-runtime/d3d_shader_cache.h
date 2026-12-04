// SPDX-License-Identifier: GPL-3.0-or-later
/* Unified disk shader cache shared by both the Direct3D 11 and SDL_GPU
   presenters (RECOMP_SHADER_CACHE). Entries are stored as <key_hex>.<ext>
   under the cache directory, written atomically via per-thread temp files,
   and pruned per extension on an amortized cadence so different shader
   formats (.dxbc, .spv, .dxil, .msl) never evict one another. */
#ifndef DOA2U_RECOMP_D3D_SHADER_CACHE_H
#define DOA2U_RECOMP_D3D_SHADER_CACHE_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

constexpr size_t kRecompD3dShaderCacheMaxBytes = 16u * 1024u * 1024u;
constexpr size_t kRecompD3dShaderCacheMaxEntries = 2048u;

/* Resolves RECOMP_SHADER_CACHE as a wide/UTF-8 safe filesystem path, or an
   empty path when unset or empty. */
std::filesystem::path recompD3dShaderCacheDir();

/* True when RECOMP_SHADER_CACHE names a non-empty cache directory. */
bool recompD3dShaderCacheEnabled();

/* Formats a 64-bit or 128-bit hash as lowercase hexadecimal (16 or 32 chars). */
std::string recompD3dShaderCacheHexKey(uint64_t hash);
std::string recompD3dShaderCacheHexKey(uint64_t hash_hi, uint64_t hash_lo);

/* Reads <cache>/<key_hex>.<extension> into `out`. Returns false (leaving `out`
   untouched) if the cache is disabled, the entry is missing/unreadable, empty,
   or larger than kRecompD3dShaderCacheMaxBytes. `extension` may be passed with
   or without a leading dot (e.g. "dxbc" or ".dxbc"). */
bool recompD3dShaderCacheRead(const char *extension, const char *key_hex,
    std::vector<uint8_t> &out);

/* Atomically writes `size` bytes to <cache>/<key_hex>.<extension>, creating
   the cache directory when missing and amortizing extension-scoped pruning
   every 64 writes per directory and extension (FIFO by write mtime, so cache
   reads perform no filesystem metadata writes on startup). Silently no-ops on
   error or when disabled. */
void recompD3dShaderCacheWrite(const char *extension, const char *key_hex,
    const void *data, size_t size);

/* Returns the hex stems of cached entries matching `extension` in the active
   cache directory (excluding temporary files). */
std::vector<std::string> recompD3dShaderCacheList(const char *extension);

#endif
