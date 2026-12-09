/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_desync_dump.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>

static std::size_t spanBytes(const RecompRamRange *spans, std::size_t count)
{
    std::size_t bytes = 0u;
    for (std::size_t i = 0u; i < count; ++i)
        if (spans[i].start < spans[i].stop) bytes += spans[i].stop - spans[i].start;
    return bytes;
}

void RecompDesyncLog::resetSession()
{
    pending_.frame = 0u;
    ringCount_ = 0u;
    for (Record &slot : ring_) slot.frame = 0u;
}

bool RecompDesyncLog::capture(std::uint32_t frame, const std::uint8_t *guestRam, std::size_t ramSize,
    const RecompRamRange *kept, std::size_t keptCount,
    const RecompRamRange *own, std::size_t ownCount, double *elapsedMs)
{
    if (guestRam == nullptr) return false;
    const auto began = std::chrono::steady_clock::now();
    std::uint64_t combined = 0u;
    if (!recomp_snapshots_hash_ranges(guestRam, ramSize, kept, keptCount, own, ownCount, &combined)) return false;
    pending_.hash = combined;
    // Each kept span alone, so a desync line can name the span that differs; the wire hash stays the combined one.
    pending_.spanCount = std::min(keptCount, maxSpans);
    for (std::size_t i = 0u; i < pending_.spanCount; ++i) {
        if (!recomp_snapshots_hash_ranges(guestRam, ramSize, &kept[i], 1u, own, ownCount, &pending_.spans[i])) {
            pending_.spans[i] = 0u;
        }
    }
    // The kept bytes as hashed, own spans zeroed, for writeDump.
    pending_.raw.resize(spanBytes(kept, keptCount));
    std::uint8_t *to = pending_.raw.data();
    for (std::size_t i = 0u; i < keptCount; ++i) {
        if (kept[i].start >= kept[i].stop) continue;
        const std::size_t length = kept[i].stop - kept[i].start;
        std::memcpy(to, guestRam + kept[i].start, length);
        for (std::size_t j = 0u; j < ownCount; ++j) {
            const std::size_t start = std::max(own[j].start, kept[i].start);
            const std::size_t stop = std::min(own[j].stop, kept[i].stop);
            if (start < stop) std::memset(to + (start - kept[i].start), 0, stop - start);
        }
        to += length;
    }
    pending_.frame = frame;
    if (elapsedMs != nullptr) {
        *elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    }
    return true;
}

bool RecompDesyncLog::confirm(std::uint32_t remoteCount, std::uint32_t *frameOut, std::uint64_t *hashOut)
{
    if (pending_.frame == 0u || remoteCount < pending_.frame) return false;
    Record &slot = ring_[ringCount_++ % RECOMP_NETPLAY_CHECKS];
    slot.frame = pending_.frame;
    slot.hash = pending_.hash;
    slot.spanCount = pending_.spanCount;
    std::memcpy(slot.spans, pending_.spans, sizeof slot.spans);
    std::swap(slot.raw, pending_.raw);
    if (frameOut != nullptr) *frameOut = pending_.frame;
    if (hashOut != nullptr) *hashOut = pending_.hash;
    pending_.frame = 0u;
    return true;
}

void RecompDesyncLog::logSpanHashes(std::uint32_t frame) const
{
    for (const Record &slot : ring_) {
        if (slot.frame != frame || slot.spanCount == 0u) continue;
        std::fprintf(stderr, "recomp netplay: desync span hashes at frame %u:", frame);
        for (std::size_t span = 0u; span < slot.spanCount; ++span)
            std::fprintf(stderr, " [%zu]=%016llx", span, static_cast<unsigned long long>(slot.spans[span]));
        std::fputc('\n', stderr);
        return;
    }
}

bool RecompDesyncLog::spanHashes(std::uint32_t frame, std::uint64_t out[maxSpans]) const
{
    for (const Record &slot : ring_) {
        if (slot.frame != frame || slot.spanCount == 0u) continue;
        for (std::size_t span = 0u; span < maxSpans; ++span) out[span] = span < slot.spanCount ? slot.spans[span] : 0u;
        return true;
    }
    return false;
}

/* Format v1 (read by tools/desync_diff.py), native little-endian integers, no padding:
     char magic[4] = "D2DS"; u32 version = 1, reason (RecompLiveEnd), player, current_frame,
     compared_frame; u64 local_hash (this side's hash of peer_frame, 0 when not held);
     u32 peer_frame; u64 peer_hash; u32 rollbacks; char digest[64] (the build digest, zero padded);
     u32 kept_count, own_count, record_count; kept_count * {u32 start, stop};
     own_count * {u32 start, stop}; then record_count records, oldest first:
     {u32 frame; u64 combined_hash; u32 span_count; span_count * u64 span_hash;
      u8 raw[sum of kept spans' sizes]: each kept span in order, own spans zeroed}. */
bool RecompDesyncLog::writeDump(const std::filesystem::path &logs, const RecompDesyncDumpMeta &meta,
    const RecompRamRange *kept, std::size_t keptCount,
    const RecompRamRange *own, std::size_t ownCount)
{
    if (logs.empty()) return false;
    unsigned &budget = meta.reportOnly ? reportDumpsWritten_ : dumpsWritten_;
    const unsigned cap = meta.reportOnly ? maxReportDumpsPerBoot : maxDumpsPerBoot;
    if (budget >= cap) return false;
    const std::size_t keptTotal = spanBytes(kept, keptCount);
    std::uint32_t records = 0u;
    for (const Record &slot : ring_) {
        if (slot.frame != 0u && slot.raw.size() == keptTotal) ++records;
    }
    if (records == 0u) return false;
    ++budget;
    ++dumpSeq_;
    const std::uint32_t nameFrame = meta.reason == RECOMP_LIVE_END_DESYNC ? meta.comparedFrame : meta.currentFrame;
    const long long now = static_cast<long long>(std::time(nullptr));
    std::error_code error;
    std::filesystem::create_directories(logs, error);
    char name[96]{};
    std::filesystem::path target;
    for (unsigned suffix = 0u; suffix < 64u; ++suffix) {
        if (suffix == 0u) {
            std::snprintf(name, sizeof name, "desync-%lld-s%u-f%u-p%u-d%u.bin", now, meta.session, nameFrame,
                meta.player, dumpSeq_);
        } else {
            std::snprintf(name, sizeof name, "desync-%lld-s%u-f%u-p%u-d%u-%u.bin", now, meta.session, nameFrame,
                meta.player, dumpSeq_, suffix + 1u);
        }
        target = logs / name;
        error.clear();
        if (!std::filesystem::exists(target, error)) break;
    }
    std::ofstream out(target, std::ios::binary);
    const auto put = [&out](const void *data, std::size_t size) {
        out.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
    };
    const auto put32 = [&put](std::uint32_t value) { put(&value, sizeof value); };
    const auto put64 = [&put](std::uint64_t value) { put(&value, sizeof value); };
    char digest[64]{};
    std::memcpy(digest, meta.digest.data(), std::min(meta.digest.size(), sizeof digest));
    put("D2DS", 4u);
    for (const std::uint32_t value : {1u, static_cast<std::uint32_t>(meta.reason), meta.player,
            meta.currentFrame, meta.comparedFrame}) {
        put32(value);
    }
    put64(meta.localHash);
    put32(meta.peerFrame);
    put64(meta.peerHash);
    put32(meta.rollbacks);
    put(digest, sizeof digest);
    put32(static_cast<std::uint32_t>(keptCount));
    put32(static_cast<std::uint32_t>(ownCount));
    put32(records);
    for (std::size_t i = 0u; i < keptCount; ++i)
        put32(static_cast<std::uint32_t>(kept[i].start)), put32(static_cast<std::uint32_t>(kept[i].stop));
    for (std::size_t i = 0u; i < ownCount; ++i)
        put32(static_cast<std::uint32_t>(own[i].start)), put32(static_cast<std::uint32_t>(own[i].stop));
    for (std::uint32_t k = 0u; k < RECOMP_NETPLAY_CHECKS; ++k) {
        const Record &slot = ring_[(ringCount_ + k) % RECOMP_NETPLAY_CHECKS]; // oldest first
        if (slot.frame == 0u || slot.raw.size() != keptTotal) continue;
        put32(slot.frame);
        put64(slot.hash);
        put32(static_cast<std::uint32_t>(slot.spanCount));
        for (std::size_t span = 0u; span < slot.spanCount; ++span) put64(slot.spans[span]);
        put(slot.raw.data(), keptTotal);
    }
    out.close();
    if (!out) {
        std::fprintf(stderr, "recomp netplay: desync spans could not be written to play-logs/%s\n", name);
        return false;
    }
    std::fprintf(stderr, "recomp netplay: desync spans went to play-logs/%s\n", name);
    return true;
}
