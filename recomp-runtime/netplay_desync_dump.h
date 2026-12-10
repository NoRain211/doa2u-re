/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_NETPLAY_DESYNC_DUMP_H
#define DOA2U_RECOMP_NETPLAY_DESYNC_DUMP_H

/* Confirmed desync-check capture ring and D2DS v1 dump writer for tools/desync_diff.py.
   Keeps each confirmed check's combined hash, per-span hashes, and kept-span bytes
   (own spans zeroed) across sessions without reallocating per match. */

#include "guest_snapshot.h"
#include "netplay.h"
extern "C" {
#include "live_fight_rules.h"
}

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct RecompDesyncDumpMeta {
    RecompLiveEnd reason = RECOMP_LIVE_END_DESYNC;
    std::uint32_t session = 0u;
    std::uint32_t player = 0u;
    std::uint32_t currentFrame = 0u;
    std::uint32_t comparedFrame = 0u;
    std::uint64_t localHash = 0u;
    std::uint32_t peerFrame = 0u;
    std::uint64_t peerHash = 0u;
    std::uint32_t rollbacks = 0u;
    std::string digest;
    bool reportOnly = false;
};

class RecompDesyncLog {
public:
    static constexpr std::size_t maxSpans = RECOMP_NETPLAY_SPANS; // a spans packet holds every span
    static constexpr unsigned maxDumpsPerBoot = 4u;
    static constexpr unsigned maxReportDumpsPerBoot = 1u;

    /* Clears pending and confirmed frames for a new match while keeping vector
       capacities so matches allocate nothing. Does not reset the per-boot dump cap. */
    void resetSession();
    /* Hashes the fight's kept spans and stages the masked bytes for frame.
       Returns false if hashing fails (caller stops with rollback:hash). */
    bool capture(std::uint32_t frame, const std::uint8_t *guestRam, std::size_t ramSize,
        const RecompRamRange *kept, std::size_t keptCount,
        const RecompRamRange *own, std::size_t ownCount, double *elapsedMs = nullptr);
    /* Hashes each kept span alone (0 when that fails) into out; returns how many, at most maxSpans. */
    static std::size_t hashSpans(const std::uint8_t *guestRam, std::size_t ramSize,
        const RecompRamRange *kept, std::size_t keptCount,
        const RecompRamRange *own, std::size_t ownCount, std::uint64_t out[maxSpans]);
    /* Moves the staged check into the confirmed ring once remoteCount reaches its frame. */
    bool confirm(std::uint32_t remoteCount, std::uint32_t *frameOut, std::uint64_t *hashOut);
    /* Copies frame's per-span hashes (zero past its span count); false when the ring no longer holds it. */
    bool spanHashes(std::uint32_t frame, std::uint64_t out[maxSpans]) const;
    /* Writes the confirmed ring as D2DS v1 to <logs>/desync-<unix>-s<session>-f<frame>-p<player>-d<dump>.bin.
       Diagnostics only: returns whether a file was written; errors are logged and play goes on. */
    bool writeDump(const std::filesystem::path &logs, const RecompDesyncDumpMeta &meta,
        const RecompRamRange *kept, std::size_t keptCount,
        const RecompRamRange *own, std::size_t ownCount);

private:
    struct Record {
        std::uint32_t frame = 0u;
        std::uint64_t hash = 0u;
        std::uint64_t spans[maxSpans]{};
        std::size_t spanCount = 0u;
        std::vector<std::uint8_t> raw;
    };

    Record pending_{};
    Record ring_[RECOMP_NETPLAY_CHECKS]{};
    std::uint32_t ringCount_ = 0u;
    unsigned dumpsWritten_ = 0u;
    unsigned reportDumpsWritten_ = 0u;
    unsigned dumpSeq_ = 0u;
};

#endif
