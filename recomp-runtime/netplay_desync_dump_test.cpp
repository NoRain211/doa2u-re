/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for RecompDesyncLog: capture/confirm ring wraparound, own[] zeroing,
   D2DS v1 binary layout, distinct filenames in the same second, and per-boot dump cap. */

#include "netplay_desync_dump.h"
#include "runtime.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

static int failures;
#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            std::fprintf(stderr, "netplay_desync_dump_test: %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

struct DumpRecord {
    std::uint32_t frame;
    std::uint64_t hash;
    std::vector<std::uint64_t> spans;
    std::vector<std::uint8_t> raw;
};
struct Dump {
    bool ok = false;
    std::uint32_t reason = 0u, player = 0u, current = 0u, compared = 0u, peerFrame = 0u, rollbacks = 0u;
    std::uint64_t local = 0u, peerHash = 0u;
    std::string digest;
    std::vector<RecompRamRange> kept, own;
    std::vector<DumpRecord> records;
};

static Dump readDump(const std::filesystem::path &path)
{
    Dump out;
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::size_t at = 0u;
    const auto take = [&](void *dst, std::size_t n) {
        if (at + n > data.size()) return false;
        std::memcpy(dst, data.data() + at, n);
        at += n;
        return true;
    };
    const auto u32 = [&](std::uint32_t &v) { return take(&v, sizeof v); };
    const auto u64 = [&](std::uint64_t &v) { return take(&v, sizeof v); };
    char magic[4]{};
    std::uint32_t version = 0u, keptCount = 0u, ownCount = 0u, recordCount = 0u;
    char digest[64]{};
    if (!take(magic, 4u) || std::memcmp(magic, "D2DS", 4u) != 0 || !u32(version) || version != 1u ||
        !u32(out.reason) || !u32(out.player) || !u32(out.current) || !u32(out.compared) || !u64(out.local) ||
        !u32(out.peerFrame) || !u64(out.peerHash) || !u32(out.rollbacks) || !take(digest, sizeof digest) ||
        !u32(keptCount) || !u32(ownCount) || !u32(recordCount)) {
        return out;
    }
    out.digest.assign(digest, strnlen(digest, sizeof digest));
    const auto readSpans = [&](std::vector<RecompRamRange> &dst, std::uint32_t count) {
        dst.resize(count);
        for (std::uint32_t i = 0u; i < count; ++i) {
            std::uint32_t start = 0u, stop = 0u;
            if (!u32(start) || !u32(stop)) return false;
            dst[i] = {start, stop};
        }
        return true;
    };
    if (!readSpans(out.kept, keptCount) || !readSpans(out.own, ownCount)) return out;
    std::size_t total = 0u;
    for (const RecompRamRange &r : out.kept) total += r.stop - r.start;
    out.records.resize(recordCount);
    for (DumpRecord &rec : out.records) {
        std::uint32_t spans = 0u;
        if (!u32(rec.frame) || !u64(rec.hash) || !u32(spans)) return out;
        rec.spans.resize(spans);
        for (std::uint64_t &h : rec.spans) if (!u64(h)) return out;
        rec.raw.resize(total);
        if (!take(rec.raw.data(), total)) return out;
    }
    out.ok = at == data.size();
    return out;
}

static std::uint64_t rehash(const Dump &dump, const DumpRecord &record)
{
    std::vector<std::uint8_t> guest(dump.kept.back().stop);
    std::size_t at = 0u;
    for (const RecompRamRange &range : dump.kept) {
        std::memcpy(guest.data() + range.start, record.raw.data() + at, range.stop - range.start);
        at += range.stop - range.start;
    }
    std::uint64_t hash = 0u;
    CHECK(recomp_snapshots_hash_ranges(guest.data(), guest.size(), dump.kept.data(), dump.kept.size(),
        dump.own.data(), dump.own.size(), &hash));
    return hash;
}

static std::vector<std::filesystem::path> listFiles(const std::filesystem::path &folder)
{
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error)) files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    return files;
}

int main()
{
    const long long unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
        ("doa2u-desync-dump-test-" + std::to_string(unique));
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    const RecompRamRange *kept = nullptr, *own = nullptr;
    std::size_t keptCount = 0u, ownCount = 0u;
    recomp_live_hash_spans(&kept, &keptCount, &own, &ownCount);
    CHECK(keptCount > 0u && kept[0].start == 0x00863a8cu && kept[0].stop > 0x0087ae02u);
    std::vector<std::uint8_t> ram(RECOMP_XBOX_RAM_SIZE, 0u);
    ram[0x00878390u] = 0x5au; // g_pause_menu_player (in own[])
    ram[0x0087ae02u] = 0xa5u; // g_pause_menu_open (in own[])
    ram[0x00863a8cu] = 0x42u; // kept byte

    RecompDesyncLog log;
    std::uint32_t confirmedFrame = 0u;
    std::uint64_t confirmedHash = 0u;

    // Empty ring writes nothing.
    RecompDesyncDumpMeta meta{};
    meta.session = 1u;
    meta.digest = "0123456789abcdef";
    CHECK(!log.writeDump(folder, meta, kept, keptCount, own, ownCount));
    CHECK(listFiles(folder).empty());

    // Capture frame 1, confirm only when remoteCount >= 1.
    double elapsed = -1.0;
    CHECK(log.capture(1u, ram.data(), ram.size(), kept, keptCount, own, ownCount, &elapsed) && elapsed >= 0.0);
    CHECK(!log.confirm(0u, &confirmedFrame, &confirmedHash));
    CHECK(log.confirm(1u, &confirmedFrame, &confirmedHash) && confirmedFrame == 1u);
    const std::uint64_t hash1 = confirmedHash;

    // Report-only dump (frame-1 desync) has its own 1-per-boot cap and does not consume real-desync slots.
    meta.reason = RECOMP_LIVE_END_DESYNC;
    meta.currentFrame = 2u;
    meta.comparedFrame = 1u;
    meta.localHash = hash1;
    meta.peerFrame = 1u;
    meta.peerHash = hash1 ^ 1u;
    meta.reportOnly = true;
    CHECK(log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // d1 (report-only 1/1)
    CHECK(!log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // report-only capped at 1
    meta.reportOnly = false;

    ram[0x00863a8cu] = 0x99u;
    CHECK(log.capture(30u, ram.data(), ram.size(), kept, keptCount, own, ownCount));
    CHECK(log.confirm(30u, &confirmedFrame, &confirmedHash) && confirmedFrame == 30u);
    const std::uint64_t hash30 = confirmedHash;
    meta.reason = RECOMP_LIVE_END_PEER_ENDED;
    meta.currentFrame = 32u;
    meta.comparedFrame = 1u;
    CHECK(log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // d2 (real 1/4)

    const std::vector<std::filesystem::path> files = listFiles(folder);
    CHECK(files.size() == 2u);
    if (files.size() == 2u) {
        CHECK(files[0].filename().string().find("-f1-p0-d1.bin") != std::string::npos);
        CHECK(files[1].filename().string().find("-f32-p0-d2.bin") != std::string::npos);
        const Dump d1 = readDump(files[0]);
        const Dump d2 = readDump(files[1]);
        CHECK(d1.ok && d1.reason == RECOMP_LIVE_END_DESYNC && d1.digest == "0123456789abcdef");
        CHECK(d1.records.size() == 1u && d1.records[0].frame == 1u && d1.records[0].hash == hash1);
        CHECK(rehash(d1, d1.records[0]) == hash1);
        CHECK(d2.ok && d2.reason == RECOMP_LIVE_END_PEER_ENDED && d2.records.size() == 2u);
        CHECK(d2.records[0].frame == 1u && d2.records[1].frame == 30u && d2.records[1].hash == hash30);
        CHECK(rehash(d2, d2.records[1]) == hash30);
        // Non-zero own[] bytes must be zeroed in the dumped span.
        CHECK(d2.records[1].raw[0x00878390u - kept[0].start] == 0u);
        CHECK(d2.records[1].raw[0x0087ae02u - kept[0].start] == 0u);
        CHECK(d2.records[1].raw[0u] == 0x99u);
    }

    // Wrap the 8-slot ring across 10 confirmed checks and verify oldest-first ordering.
    log.resetSession();
    for (std::uint32_t i = 1u; i <= 10u; ++i) {
        const std::uint32_t frame = i * 30u;
        ram[0x00863a8cu] = static_cast<std::uint8_t>(i);
        CHECK(log.capture(frame, ram.data(), ram.size(), kept, keptCount, own, ownCount));
        CHECK(log.confirm(frame, &confirmedFrame, &confirmedHash) && confirmedFrame == frame);
    }
    meta.session = 2u;
    meta.reason = RECOMP_LIVE_END_DESYNC;
    meta.comparedFrame = 300u;
    CHECK(log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // d3 (real 2/4)
    CHECK(log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // d4 (real 3/4)
    CHECK(log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // d5 (real 4/4)
    CHECK(!log.writeDump(folder, meta, kept, keptCount, own, ownCount)); // capped at 4 real dumps per boot

    // A fresh process (new RecompDesyncLog) writing in the same second avoids overwriting an existing file.
    RecompDesyncLog secondRun;
    CHECK(secondRun.capture(30u, ram.data(), ram.size(), kept, keptCount, own, ownCount));
    CHECK(secondRun.confirm(30u, &confirmedFrame, &confirmedHash));
    meta.session = 1u;
    meta.comparedFrame = 1u;
    meta.reportOnly = true;
    CHECK(secondRun.writeDump(folder, meta, kept, keptCount, own, ownCount));

    const std::vector<std::filesystem::path> all = listFiles(folder);
    CHECK(all.size() == 6u);
    if (all.size() == 6u) {
        // Find the wrapped d3 dump (session 2, frame 300).
        const auto it = std::find_if(all.begin(), all.end(), [](const std::filesystem::path &p) {
            return p.filename().string().find("-s2-f300-p0-d3.bin") != std::string::npos;
        });
        CHECK(it != all.end());
        if (it != all.end()) {
            const Dump wrapped = readDump(*it);
            CHECK(wrapped.ok && wrapped.records.size() == RECOMP_NETPLAY_CHECKS);
            for (std::size_t i = 0u; i < wrapped.records.size(); ++i)
                CHECK(wrapped.records[i].frame == (i + 3u) * 30u); // frames 90..300 oldest first
        }
    }

    std::filesystem::remove_all(folder, error);
    if (failures != 0) {
        std::fprintf(stderr, "netplay_desync_dump_test: %d check(s) failed\n", failures);
        return 1;
    }
    std::fprintf(stderr, "netplay_desync_dump_test: all checks passed\n");
    return 0;
}
