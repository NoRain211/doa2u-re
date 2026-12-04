// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_shader_cache.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

constexpr uint64_t kPruneInterval = 64u;
constexpr size_t kMaxCacheLimitOverride = 65536u;
constexpr auto kOrphanTempAge = std::chrono::hours(1);

std::mutex cache_prune_lock;
std::mutex cache_cadence_lock;
std::atomic<uint64_t> cache_tmp_seq{0u};
std::map<std::pair<std::filesystem::path, std::string>, uint64_t> cache_write_counts;

bool isAsciiAlnum(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isAsciiHex(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

char toAsciiLower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
}

bool normalizeExtension(const char *extension, std::string &out)
{
    if (extension == nullptr) return false;
    if (extension[0] == '.') ++extension;
    if (extension[0] == '\0') return false;
    std::string normalized = ".";
    for (size_t i = 0u; extension[i] != '\0'; ++i) {
        if (i >= 16u || !isAsciiAlnum(static_cast<unsigned char>(extension[i]))) return false;
        normalized.push_back(toAsciiLower(static_cast<unsigned char>(extension[i])));
    }
    out = std::move(normalized);
    return true;
}

bool validHexKey(const char *key_hex)
{
    if (key_hex == nullptr || key_hex[0] == '\0') return false;
    for (size_t i = 0u; key_hex[i] != '\0'; ++i) {
        if (i >= 128u || !isAsciiHex(static_cast<unsigned char>(key_hex[i]))) return false;
    }
    return true;
}

bool extensionMatches(const std::filesystem::path &path, const std::string &normalized_ext)
{
    const std::filesystem::path ext_path = path.extension();
    if (ext_path.empty()) return false;
    const auto native = ext_path.native();
    if (native.size() != normalized_ext.size()) return false;
    for (size_t i = 0u; i < native.size(); ++i) {
        using UnsignedChar = std::make_unsigned_t<std::filesystem::path::value_type>;
        const UnsignedChar ch = static_cast<UnsignedChar>(native[i]);
        if (ch > 127u) return false;
        if (toAsciiLower(static_cast<unsigned char>(ch)) != normalized_ext[i]) return false;
    }
    return true;
}

bool isTempFilename(const std::filesystem::path &path)
{
    const auto name = path.filename().native();
#ifdef _WIN32
    return name.find(L".tmp.") != std::wstring::npos;
#else
    return name.find(".tmp.") != std::string::npos;
#endif
}

bool stemToAsciiHex(const std::filesystem::path &path, std::string &out)
{
    const auto stem = path.stem().native();
    if (stem.empty() || stem.size() > 128u) return false;
    std::string ascii;
    ascii.reserve(stem.size());
    for (const auto raw : stem) {
        using UnsignedChar = std::make_unsigned_t<std::filesystem::path::value_type>;
        const UnsignedChar ch = static_cast<UnsignedChar>(raw);
        if (ch > 127u || !isAsciiHex(static_cast<unsigned char>(ch))) return false;
        ascii.push_back(static_cast<char>(ch));
    }
    out = std::move(ascii);
    return true;
}

size_t cacheEntryLimit()
{
    const char *text = std::getenv("RECOMP_SHADER_CACHE_LIMIT");
    if (text == nullptr || text[0] < '0' || text[0] > '9') return kRecompD3dShaderCacheMaxEntries;
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || parsed == 0ul) return kRecompD3dShaderCacheMaxEntries;
    return parsed > kMaxCacheLimitOverride ? kMaxCacheLimitOverride : static_cast<size_t>(parsed);
}

std::filesystem::path entryPath(const std::filesystem::path &dir,
    const std::string &normalized_ext, const char *key_hex)
{
    std::string filename(key_hex);
    filename += normalized_ext;
    return dir / filename;
}

void pruneCacheDirectory(const std::filesystem::path &dir, const std::string &normalized_ext)
{
    std::lock_guard<std::mutex> lock(cache_prune_lock);
    const size_t max_entries = cacheEntryLimit();
    const auto now = std::filesystem::file_time_type::clock::now();
    std::error_code ec;
    std::vector<std::filesystem::path> matching;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || entry_ec) continue;
        const std::filesystem::path &path = it->path();
        if (isTempFilename(path)) {
            std::error_code time_ec;
            const auto mtime = std::filesystem::last_write_time(path, time_ec);
            if (!time_ec && now > mtime && (now - mtime) >= kOrphanTempAge) {
                std::error_code remove_ec;
                std::filesystem::remove(path, remove_ec);
            }
            continue;
        }
        if (!extensionMatches(path, normalized_ext)) continue;
        std::string key;
        if (!stemToAsciiHex(path, key)) continue;
        matching.push_back(path);
    }
    if (matching.size() <= max_entries) return;

    struct TimedEntry {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
    };
    std::vector<TimedEntry> timed;
    timed.reserve(matching.size());
    for (std::filesystem::path &path : matching) {
        std::error_code time_ec;
        const auto mtime = std::filesystem::last_write_time(path, time_ec);
        if (time_ec) continue;
        timed.push_back({std::move(path), mtime});
    }
    if (timed.size() <= max_entries) return;

    /* Evict FIFO by write mtime (not LRU) so reads never pay for filesystem
       metadata writes during shader startup. */
    const size_t keep = max_entries > 4u ? (max_entries * 3u) / 4u
        : (max_entries > 1u ? max_entries - 1u : 1u);
    if (timed.size() <= keep) return;
    const size_t remove_count = timed.size() - keep;
    std::nth_element(
        timed.begin(),
        timed.begin() + static_cast<std::ptrdiff_t>(remove_count),
        timed.end(),
        [](const TimedEntry &a, const TimedEntry &b) { return a.mtime < b.mtime; });
    for (size_t i = 0u; i < remove_count; ++i) {
        std::error_code remove_ec;
        std::filesystem::remove(timed[i].path, remove_ec);
    }
}

} // namespace

std::filesystem::path recompD3dShaderCacheDir()
{
#ifdef _WIN32
    const wchar_t *folder = _wgetenv(L"RECOMP_SHADER_CACHE");
    if (folder == nullptr || folder[0] == L'\0') return {};
    return std::filesystem::path(folder);
#else
    const char *folder = std::getenv("RECOMP_SHADER_CACHE");
    if (folder == nullptr || folder[0] == '\0') return {};
    return std::filesystem::path(folder);
#endif
}

bool recompD3dShaderCacheEnabled()
{
    return !recompD3dShaderCacheDir().empty();
}

std::string recompD3dShaderCacheHexKey(uint64_t hash)
{
    char text[24];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string recompD3dShaderCacheHexKey(uint64_t hash_hi, uint64_t hash_lo)
{
    char text[40];
    std::snprintf(text, sizeof text, "%016llx%016llx",
        static_cast<unsigned long long>(hash_hi),
        static_cast<unsigned long long>(hash_lo));
    return text;
}

bool recompD3dShaderCacheRead(const char *extension, const char *key_hex,
    std::vector<uint8_t> &out)
{
    std::string normalized_ext;
    if (!normalizeExtension(extension, normalized_ext) || !validHexKey(key_hex)) return false;
    const std::filesystem::path dir = recompD3dShaderCacheDir();
    if (dir.empty()) return false;
    const std::filesystem::path path = entryPath(dir, normalized_ext, key_hex);

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return false;
    const std::streampos end_pos = file.tellg();
    if (end_pos <= 0 || static_cast<uint64_t>(end_pos) > kRecompD3dShaderCacheMaxBytes) {
        return false;
    }
    const size_t size = static_cast<size_t>(end_pos);
    std::vector<uint8_t> buffer(size);
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(size)) ||
        file.gcount() != static_cast<std::streamsize>(size) ||
        file.peek() != std::char_traits<char>::eof()) {
        return false;
    }
    out = std::move(buffer);
    return true;
}

void recompD3dShaderCacheWrite(const char *extension, const char *key_hex,
    const void *data, size_t size)
{
    if (data == nullptr || size == 0u || size > kRecompD3dShaderCacheMaxBytes) return;
    std::string normalized_ext;
    if (!normalizeExtension(extension, normalized_ext) || !validHexKey(key_hex)) return;
    const std::filesystem::path dir = recompD3dShaderCacheDir();
    if (dir.empty()) return;

    // A runner started without tools/run_game.py may name a folder nobody created yet.
    std::error_code ignored;
    std::filesystem::create_directories(dir, ignored);

    const std::filesystem::path target = entryPath(dir, normalized_ext, key_hex);
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    const size_t tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
    const uint64_t seq = cache_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path partial = target;
    partial += ".tmp." + std::to_string(pid) + "." + std::to_string(tid) + "." + std::to_string(seq);

    bool wrote = false;
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        if (file) {
            file.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
            file.flush();
            wrote = static_cast<bool>(file);
        }
    }
    if (!wrote) {
        std::filesystem::remove(partial, ignored);
        return;
    }

#ifdef _WIN32
    if (!MoveFileExW(partial.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(partial, ignored);
        return;
    }
#else
    if (std::rename(partial.c_str(), target.c_str()) != 0) {
        std::filesystem::remove(partial, ignored);
        return;
    }
#endif

    uint64_t write_num = 0u;
    {
        std::lock_guard<std::mutex> lock(cache_cadence_lock);
        write_num = ++cache_write_counts[{dir, normalized_ext}];
    }
    if ((write_num % kPruneInterval) == 0u) {
        pruneCacheDirectory(dir, normalized_ext);
    }
}

std::vector<std::string> recompD3dShaderCacheList(const char *extension)
{
    std::vector<std::string> keys;
    std::string normalized_ext;
    if (!normalizeExtension(extension, normalized_ext)) return keys;
    const std::filesystem::path dir = recompD3dShaderCacheDir();
    if (dir.empty()) return keys;

    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || entry_ec) continue;
        const std::filesystem::path &path = it->path();
        if (isTempFilename(path) || !extensionMatches(path, normalized_ext)) continue;
        std::string key;
        if (stemToAsciiHex(path, key)) keys.push_back(std::move(key));
    }
    return keys;
}
