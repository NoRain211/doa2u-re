#ifndef RECOMP_GUEST_SNAPSHOT_H
#define RECOMP_GUEST_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Save points of guest RAM for rollback. Each save stores only the pages
   changed since the previous one; a fight frame changes about 260 of the
   16,384. Callers must stop every host thread that writes guest RAM (guest
   threads, host read workers) around init, save and load. */
enum { RECOMP_SNAPSHOT_PAGE_SIZE = 0x1000u };
enum { RECOMP_SNAPSHOT_HASH_RANGES = 96u };

/* Guest RAM offsets [start, stop). */
typedef struct RecompRamRange {
    size_t start, stop;
} RecompRamRange;

typedef struct RecompSnapshotRecord {
    uint32_t *pages;
    uint8_t *data;
    size_t count;
    size_t capacity;
} RecompSnapshotRecord;

typedef struct RecompGuestSnapshots {
    uint8_t *ram;
    size_t size;
    bool write_watch;
    int pagemap_fd;       /* Linux write watch: /proc/self/pagemap, open while write_watch */
    uint8_t *shadow;      /* RAM as of the newest save */
    void **watch_addresses;
    uint8_t *restored;    /* load: one bit per page already written */
    /* Each record holds the pages that step one save back to the one before. */
    RecompSnapshotRecord *records;
    size_t slot_count;
    size_t newest;
    size_t depth;
    /* recomp_snapshots_hash: each page's hash, their sum, the ranges read as
       zero, and one bit per page whose shadow changed since it was hashed. */
    uint64_t *page_hashes;
    uint8_t *hash_stale;
    uint64_t hash;
    RecompRamRange hash_ignored[RECOMP_SNAPSHOT_HASH_RANGES];
    size_t hash_ignored_count;
} RecompGuestSnapshots;

/* Zeroed guest RAM. On Windows, and on Linux 6.7+ (userfaultfd async
   write-protect), the block tracks writes, which must be chosen at
   allocation; *write_watch reports whether it does. Elsewhere, or when the
   kernel refuses, it is false and saves compare every page. */
uint8_t *recomp_guest_ram_allocate(size_t size, bool *write_watch);
void recomp_guest_ram_free(uint8_t *ram);

/* Takes the first save point. load can then go up to slot_count saves back. */
bool recomp_snapshots_init(RecompGuestSnapshots *snapshots, uint8_t *ram, size_t size,
    bool write_watch, size_t slot_count);
/* On allocation failure the history is dropped and the current RAM becomes
   the only save point. */
bool recomp_snapshots_save(RecompGuestSnapshots *snapshots);
/* Restores the save `back` saves before the newest (0 is the newest) and
   discards the later ones. Out of range fails without touching RAM. */
bool recomp_snapshots_load(RecompGuestSnapshots *snapshots, size_t back);
/* A hash of the RAM as of the newest save or load, reading the ignored
   ranges (at most RECOMP_SNAPSHOT_HASH_RANGES) as zero. The first call
   hashes every page; a later one hashes the pages that saves and loads have
   changed since, each once, and the pages of its ranges and the last call's
   when those differ. False when out of memory. */
bool recomp_snapshots_hash(RecompGuestSnapshots *snapshots, const RecompRamRange *ignored,
    size_t count, uint64_t *hash);
/* The same hash as recomp_snapshots_hash over `ram` with everything outside
   the sorted, non-overlapping `kept` spans and inside `ignored` read as zero,
   but computed from the kept pages alone. Needs no snapshot and no cache, so
   a caller that hashes a few pages need not save first. False when a kept span
   lies past `size`. */
bool recomp_snapshots_hash_ranges(const uint8_t *ram, size_t size, const RecompRamRange *kept,
    size_t kept_count, const RecompRamRange *ignored, size_t ignored_count, uint64_t *hash);
/* Forgets every save point and takes the current RAM as the first, as init
   does, keeping the shadow and snapshot-ring buffers (any full-RAM hash cache
   is dropped). */
void recomp_snapshots_reset(RecompGuestSnapshots *snapshots);
void recomp_snapshots_free(RecompGuestSnapshots *snapshots);

#ifdef __cplusplus
}
#endif

#endif
