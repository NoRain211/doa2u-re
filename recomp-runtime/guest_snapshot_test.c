#include "guest_snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

enum { PAGE = RECOMP_SNAPSHOT_PAGE_SIZE, PAGES = 256, RAM_SIZE = PAGES * PAGE };

static uint8_t initial[RAM_SIZE];
static uint8_t first[RAM_SIZE];
static uint8_t second[RAM_SIZE];

static int fail(const char *mode, const char *what)
{
    fprintf(stderr, "guest snapshot (%s): %s\n", mode, what);
    return 1;
}

static void fill(uint8_t *ram, size_t page, uint8_t value)
{
    memset(ram + page * PAGE, value, PAGE);
}

/* What a fresh snapshot of ram hashes to, against which the incremental one is checked. */
static uint64_t fresh_hash(uint8_t *ram, const RecompRamRange *ignored, size_t count)
{
    RecompGuestSnapshots t;
    uint64_t hash = 0u;
    if (recomp_snapshots_init(&t, ram, RAM_SIZE, false, 1u)) (void)recomp_snapshots_hash(&t, ignored, count, &hash);
    recomp_snapshots_free(&t);
    return hash;
}

#ifdef _WIN32
/* Host read workers fill guest RAM with ReadFile; write watch must see it. */
static bool read_file_into(uint8_t *target)
{
    char directory[MAX_PATH];
    char path[MAX_PATH];
    uint8_t bytes[PAGE];
    DWORD done = 0u;
    if (GetTempPathA(MAX_PATH, directory) == 0u ||
        GetTempFileNameA(directory, "rgs", 0u, path) == 0u) {
        return false;
    }
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    memset(bytes, 0x5a, sizeof bytes);
    const bool ok = WriteFile(file, bytes, PAGE, &done, NULL) && done == PAGE &&
        SetFilePointer(file, 0, NULL, FILE_BEGIN) == 0u &&
        ReadFile(file, target, PAGE, &done, NULL) && done == PAGE && target[0] == 0x5au;
    CloseHandle(file);
    return ok;
}
#endif

static int run(uint8_t *ram, bool write_watch, const char *mode)
{
    RecompGuestSnapshots s;
    for (size_t i = 0u; i < RAM_SIZE; ++i) ram[i] = (uint8_t)(i * 7u);
    memcpy(initial, ram, RAM_SIZE);
    if (!recomp_snapshots_init(&s, ram, RAM_SIZE, write_watch, 2u)) return fail(mode, "init");

    ram[3 * PAGE + 5] = 0xaau;
    if (!recomp_snapshots_save(&s)) return fail(mode, "first save");
    memcpy(first, ram, RAM_SIZE);
    fill(ram, 3, 0xbb);
    fill(ram, 10, 0xcc);
    if (!recomp_snapshots_save(&s)) return fail(mode, "second save");
    memcpy(second, ram, RAM_SIZE);

    fill(ram, 20, 0xdd);
    if (!recomp_snapshots_load(&s, 0u) || memcmp(ram, second, RAM_SIZE) != 0) {
        return fail(mode, "load did not undo unsaved writes");
    }
#ifdef _WIN32
    if (write_watch) {
        if (!read_file_into(ram + 30 * PAGE)) return fail(mode, "ReadFile into guest RAM");
        if (!recomp_snapshots_load(&s, 0u) || memcmp(ram, second, RAM_SIZE) != 0) {
            return fail(mode, "write watch missed a ReadFile write");
        }
    }
#endif
    fill(ram, 5, 0xee);
    if (!recomp_snapshots_load(&s, 1u) || memcmp(ram, first, RAM_SIZE) != 0) {
        return fail(mode, "load one back");
    }
    if (!recomp_snapshots_load(&s, 1u) || memcmp(ram, initial, RAM_SIZE) != 0) {
        return fail(mode, "load back to init");
    }
    if (recomp_snapshots_load(&s, 1u) || memcmp(ram, initial, RAM_SIZE) != 0) {
        return fail(mode, "load past the history changed RAM");
    }

    /* A third save drops the oldest: two saves back is the limit. */
    ram[0] ^= 1u;
    if (!recomp_snapshots_save(&s)) return fail(mode, "ring save 1");
    memcpy(first, ram, RAM_SIZE);
    ram[PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s)) return fail(mode, "ring save 2");
    ram[2 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s)) return fail(mode, "ring save 3");
    if (recomp_snapshots_load(&s, 3u)) return fail(mode, "load past a full ring");
    if (!recomp_snapshots_load(&s, 2u) || memcmp(ram, first, RAM_SIZE) != 0) {
        return fail(mode, "load across the ring");
    }
    /* A page in both undone records takes the older value, and unsaved writes go. */
    memcpy(first, ram, RAM_SIZE);
    fill(ram, 7, 0x11);
    if (!recomp_snapshots_save(&s)) return fail(mode, "overlap save 1");
    fill(ram, 7, 0x22);
    fill(ram, 8, 0x22);
    if (!recomp_snapshots_save(&s)) return fail(mode, "overlap save 2");
    fill(ram, 7, 0x33);
    fill(ram, 9, 0x33);
    if (!recomp_snapshots_load(&s, 2u) || memcmp(ram, first, RAM_SIZE) != 0) {
        return fail(mode, "load through a page saved twice");
    }

    /* A page written with the bytes it held is no change. */
    ram[12 * PAGE] = first[12 * PAGE];
    if (!recomp_snapshots_save(&s) || s.records[s.newest].count != 0u) {
        return fail(mode, "an unchanged page was saved");
    }
    /* Tracking starts again once most of its pages have stopped changing, and
       still sees every later write. */
    for (size_t page = 100u; page < 250u; ++page) fill(ram, page, 0x44);
    if (!recomp_snapshots_save(&s)) return fail(mode, "wide save");
    memcpy(first, ram, RAM_SIZE);
    ram[100 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s)) return fail(mode, "narrow save");
    memcpy(second, ram, RAM_SIZE);
    ram[101 * PAGE] ^= 1u;
    ram[200 * PAGE] ^= 1u;
    if (!recomp_snapshots_load(&s, 0u) || memcmp(ram, second, RAM_SIZE) != 0) {
        return fail(mode, "a write after tracking started again");
    }
    ram[102 * PAGE] ^= 1u;
    if (!recomp_snapshots_load(&s, 1u) || memcmp(ram, first, RAM_SIZE) != 0) {
        return fail(mode, "load after tracking started again");
    }

    /* The hash follows saves, loads and moved ranges as a fresh pass would. */
    const RecompRamRange ignored[] = {{3 * PAGE + 4, 3 * PAGE + 8}, {40 * PAGE, 42 * PAGE}};
    uint64_t hash = 0u, again = 0u;
    if (!recomp_snapshots_hash(&s, ignored, 2u, &hash) || hash != fresh_hash(ram, ignored, 2u)) {
        return fail(mode, "first hash");
    }
    ram[3 * PAGE + 5] ^= 0x10u;
    ram[41 * PAGE + 7] ^= 1u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_hash(&s, ignored, 2u, &again) || again != hash) {
        return fail(mode, "an ignored byte changed the hash");
    }
    ram[3 * PAGE + 9] ^= 1u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_hash(&s, ignored, 2u, &again) || again == hash ||
        again != fresh_hash(ram, ignored, 2u)) {
        return fail(mode, "hash after a save");
    }
    if (!recomp_snapshots_load(&s, 1u) || !recomp_snapshots_hash(&s, ignored, 2u, &again) || again != hash) {
        return fail(mode, "hash after a load");
    }
    if (!recomp_snapshots_hash(&s, NULL, 0u, &again) || again == hash || again != fresh_hash(ram, NULL, 0u)) {
        return fail(mode, "hash after the ranges moved");
    }
    /* Pages changed by several saves and a load are hashed at the next call. */
    ram[50 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s)) return fail(mode, "hash save 1");
    ram[50 * PAGE] ^= 2u;
    ram[51 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_load(&s, 1u)) return fail(mode, "hash save 2 and load");
    ram[52 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_hash(&s, NULL, 0u, &hash) ||
        hash == again || hash != fresh_hash(ram, NULL, 0u)) {
        return fail(mode, "hash after saves and a load without one between");
    }
    recomp_snapshots_free(&s);
    return 0;
}

/* A save grows its record as pages are found, and a load takes pages an undone
   record holds from it, not from the shadow, whatever the live RAM holds. */
static int fused(uint8_t *ram, bool write_watch, const char *mode)
{
    RecompGuestSnapshots s;
    memset(ram, 0, RAM_SIZE);
    if (!recomp_snapshots_init(&s, ram, RAM_SIZE, write_watch, 3u)) return fail(mode, "fused init");
    for (size_t page = 0u; page < 200u; ++page) fill(ram, page, (uint8_t)(page + 1u));
    if (!recomp_snapshots_save(&s) || s.records[s.newest].count != 200u || s.records[s.newest].capacity < 200u) {
        return fail(mode, "a save of 200 pages did not grow its record");
    }
    memcpy(first, ram, RAM_SIZE);
    for (size_t page = 50u; page < 120u; ++page) fill(ram, page, 0xa1);
    if (!recomp_snapshots_save(&s) || s.records[s.newest].count != 70u) return fail(mode, "narrow fused save");
    memcpy(second, ram, RAM_SIZE);
    for (size_t page = 100u; page < 130u; ++page) fill(ram, page, 0xa2);
    if (!recomp_snapshots_save(&s)) return fail(mode, "third fused save");
    /* Pages 100..129 are in an undone record and written since; 220 is only written since. */
    fill(ram, 110, 0xff);
    fill(ram, 220, 0xff);
    if (!recomp_snapshots_load(&s, 1u) || memcmp(ram, second, RAM_SIZE) != 0) {
        return fail(mode, "load over pages an undone record holds");
    }
    fill(ram, 60, 0xee);
    fill(ram, 220, 0xee);
    if (!recomp_snapshots_load(&s, 1u) || memcmp(ram, first, RAM_SIZE) != 0) {
        return fail(mode, "load one back after a load");
    }
    ram[130 * PAGE] ^= 1u;
    if (!recomp_snapshots_save(&s) || s.records[s.newest].count != 1u) {
        return fail(mode, "a save after a load kept the load's own writes");
    }
    recomp_snapshots_free(&s);
    return 0;
}

#ifdef _WIN32
/* A failed save marks every page for hashing; with fewer pages than its
   bitmap has bits, only real pages are hashed. GetWriteWatch fails on RAM
   allocated without MEM_WRITE_WATCH, which fails the save. */
static int failed_save_hash(void)
{
    enum { SMALL_SIZE = 3 * PAGE };
    static uint8_t ram[SMALL_SIZE];
    RecompGuestSnapshots s = {0}, t = {0};
    uint64_t hash = 0u, fresh = 1u;
    bool ok = recomp_snapshots_init(&s, ram, SMALL_SIZE, true, 1u) && recomp_snapshots_hash(&s, NULL, 0u, &hash);
    ram[PAGE] = 1u;
    ok = ok && !recomp_snapshots_save(&s) && recomp_snapshots_hash(&s, NULL, 0u, &hash) &&
        recomp_snapshots_init(&t, ram, SMALL_SIZE, false, 1u) && recomp_snapshots_hash(&t, NULL, 0u, &fresh) &&
        hash == fresh;
    recomp_snapshots_free(&s);
    recomp_snapshots_free(&t);
    return ok ? 0 : fail("failed save", "hash after a failed save of three pages");
}
#endif

/* The hash of the kept spans alone is the whole-RAM hash with the rest read as zero, bit for bit. */
static int hash_ranges(void)
{
    static uint8_t ram[PAGES * PAGE];
    for (size_t i = 0u; i < sizeof ram; ++i) ram[i] = (uint8_t)(i * 2654435761u >> 13);
    /* Sorted: two spans in one page, a whole page, one wholly inside an ignored span,
       and one whose bytes all go. */
    const RecompRamRange kept[] = {{3 * PAGE + 100, 5 * PAGE + 50}, {5 * PAGE + 60, 5 * PAGE + 200},
        {9 * PAGE, 10 * PAGE}, {20 * PAGE + 8, 20 * PAGE + 16}, {30 * PAGE, 31 * PAGE}};
    const RecompRamRange own[] = {{3 * PAGE + 300, 3 * PAGE + 400}, {4 * PAGE, 5 * PAGE},
        {9 * PAGE + 4, 9 * PAGE + 8}, {20 * PAGE + 8, 20 * PAGE + 16}, {30 * PAGE, 31 * PAGE}};
    RecompRamRange ignored[16];
    size_t count = 0u, from = 0u, next_own = 0u;
    for (size_t i = 0u; i < sizeof kept / sizeof *kept; ++i) {
        if (kept[i].start > from) ignored[count++] = (RecompRamRange){from, kept[i].start};
        while (next_own < sizeof own / sizeof *own && own[next_own].start < kept[i].stop)
            ignored[count++] = own[next_own++];
        from = kept[i].stop;
    }
    ignored[count++] = (RecompRamRange){from, RAM_SIZE};
    uint64_t direct = 0u;
    if (!recomp_snapshots_hash_ranges(ram, RAM_SIZE, kept, sizeof kept / sizeof *kept, own,
            sizeof own / sizeof *own, &direct)) {
        return fail("hash ranges", "kept spans");
    }
    if (direct != fresh_hash(ram, ignored, count)) return fail("hash ranges", "differs from the whole-RAM hash");
    ram[3 * PAGE + 350] ^= 1u; /* ignored */
    ram[100 * PAGE] ^= 1u;     /* outside */
    uint64_t again = 0u;
    if (!recomp_snapshots_hash_ranges(ram, RAM_SIZE, kept, sizeof kept / sizeof *kept, own,
            sizeof own / sizeof *own, &again) || again != direct) {
        return fail("hash ranges", "a byte that is not kept changed the hash");
    }
    ram[3 * PAGE + 101] ^= 1u;
    if (!recomp_snapshots_hash_ranges(ram, RAM_SIZE, kept, sizeof kept / sizeof *kept, own,
            sizeof own / sizeof *own, &again) || again == direct) {
        return fail("hash ranges", "a kept byte did not change the hash");
    }
    const RecompRamRange past = {RAM_SIZE - 8u, RAM_SIZE + 8u};
    return recomp_snapshots_hash_ranges(ram, RAM_SIZE, &past, 1u, NULL, 0u, &again)
        ? fail("hash ranges", "a span past the end was hashed") : 0;
}

/* A reset keeps the buffers and starts the history from the current RAM. */
static int reset(void)
{
    static uint8_t ram[PAGES * PAGE];
    RecompGuestSnapshots s;
    uint64_t hash = 0u;
    if (!recomp_snapshots_init(&s, ram, sizeof ram, false, 2u)) return fail("reset", "init");
    ram[PAGE] = 1u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_hash(&s, NULL, 0u, &hash)) return fail("reset", "save");
    uint8_t *shadow = s.shadow;
    ram[2 * PAGE] = 2u;
    recomp_snapshots_reset(&s);
    if (s.shadow != shadow || s.depth != 0u || recomp_snapshots_load(&s, 1u)) return fail("reset", "history kept");
    ram[3 * PAGE] = 3u;
    if (!recomp_snapshots_load(&s, 0u) || ram[3 * PAGE] != 0u || ram[2 * PAGE] != 2u) {
        return fail("reset", "load did not return to the reset RAM");
    }
    ram[4 * PAGE] = 4u;
    uint64_t later = 0u;
    if (!recomp_snapshots_save(&s) || !recomp_snapshots_load(&s, 1u) || ram[4 * PAGE] != 0u ||
        !recomp_snapshots_hash(&s, NULL, 0u, &later) || later != fresh_hash(ram, NULL, 0u)) {
        return fail("reset", "save and load after a reset");
    }
    recomp_snapshots_free(&s);
    return 0;
}

/* Allocate, snapshot, undo and free twice over: a freed block's tracking must
   not leak into the next, and a failed or absent tracker only costs speed. */
static int allocated(void)
{
    for (int round = 0; round < 2; ++round) {
        bool write_watch = false;
        uint8_t *ram = recomp_guest_ram_allocate(RAM_SIZE, &write_watch);
        RecompGuestSnapshots s;
        if (ram == NULL || !recomp_snapshots_init(&s, ram, RAM_SIZE, write_watch, 2u)) {
            return fail("allocated", "allocate and init");
        }
#ifdef _WIN32
        if (!s.write_watch) return fail("allocated", "Windows RAM is not watched");
#endif
        if (s.write_watch != write_watch) return fail("allocated", "init dropped write watch");
        fill(ram, 40, 0x41);
        fill(ram, 41, 0x42);
        if (!recomp_snapshots_save(&s) || s.records[s.newest].count != 2u) return fail("allocated", "save");
        fill(ram, 42, 0x43);
        if (!recomp_snapshots_load(&s, 1u) || ram[40 * PAGE] != 0u || ram[42 * PAGE] != 0u) {
            return fail("allocated", "load");
        }
        recomp_snapshots_free(&s);
        recomp_guest_ram_free(ram);
    }
    return 0;
}

int main(void)
{
    if (hash_ranges() != 0 || reset() != 0 || allocated() != 0) return 1;
#ifdef _WIN32
    if (failed_save_hash() != 0) return 1;
#endif
    bool write_watch = false;
    uint8_t *ram = recomp_guest_ram_allocate(RAM_SIZE, &write_watch);
    if (ram == NULL) return fail("allocate", "guest RAM");
    int result = run(ram, write_watch, write_watch ? "write watch" : "page compare");
    if (result == 0) result = fused(ram, write_watch, write_watch ? "write watch" : "page compare");
    recomp_guest_ram_free(ram);
    if (result != 0) return result;
    /* The page-compare path runs on every host. */
    uint8_t *plain = calloc(RAM_SIZE, 1u);
    if (plain == NULL) return fail("allocate", "plain RAM");
    result = run(plain, false, "page compare");
    if (result == 0) result = fused(plain, false, "page compare");
#ifndef _WIN32
    /* Hosts without write watch compare every page even when it is asked for. */
    if (result == 0) result = run(plain, true, "write watch asked, page compare");
#endif
    free(plain);
    /* Nine pages: the stale bitmap's last byte has bits past the last page. */
    static uint8_t odd[9 * PAGE];
    RecompGuestSnapshots o = {0}, t = {0};
    uint64_t hash = 0u, fresh = 1u;
    if (result == 0 && (!recomp_snapshots_init(&o, odd, sizeof odd, false, 2u) ||
        !recomp_snapshots_hash(&o, NULL, 0u, &hash))) result = fail("nine pages", "init");
    if (result == 0) {
        fill(odd, 8u, 7u);
        if (!recomp_snapshots_save(&o) || !recomp_snapshots_hash(&o, NULL, 0u, &hash) ||
            !recomp_snapshots_init(&t, odd, sizeof odd, false, 1u) ||
            !recomp_snapshots_hash(&t, NULL, 0u, &fresh) || hash != fresh) {
            result = fail("nine pages", "hash after a save of the last page");
        }
        recomp_snapshots_free(&t);
    }
    recomp_snapshots_free(&o);
    if (result == 0) printf("guest snapshot: write watch=%d ok\n", write_watch ? 1 : 0);
    return result;
}
