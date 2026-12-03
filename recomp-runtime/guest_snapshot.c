#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "guest_snapshot.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(UFFD_FEATURE_WP_ASYNC) && defined(UFFD_FEATURE_WP_UNPOPULATED) && \
    defined(UFFDIO_WRITEPROTECT_MODE_WP) && defined(PAGEMAP_SCAN) && defined(SYS_userfaultfd)
#define RECOMP_LINUX_WRITE_WATCH 1
#endif
#endif

enum { PAGE = RECOMP_SNAPSHOT_PAGE_SIZE };

#ifdef RECOMP_LINUX_WRITE_WATCH
/* Linux 6.7+ async write-protect: writes clear the protection with no fault
   handler or signal, and PAGEMAP_SCAN lists the pages written since it was
   armed, as GetWriteWatch does. The userfaultfd must stay open while the RAM
   lives, so each tracked block keeps one here. */
enum { RAM_SLOTS = 8 };
static struct { uint8_t *base; size_t size; int uffd; } ram_slots[RAM_SLOTS];
/* shortcut: the table is unlocked, as allocate and free run on the main thread. */

static int ram_slot(const uint8_t *ram)
{
    for (int i = 0; ram != NULL && i < RAM_SLOTS; ++i) {
        if (ram_slots[i].base == ram) return i;
    }
    return -1;
}

/* Fills up to `vec_len` regions of written pages in [start, end); the walk
   stops at *walk_end, short of `end` only when the regions ran out. */
static long scan_written(int pagemap, uintptr_t start, uintptr_t end, struct page_region *vec,
    size_t vec_len, uintptr_t *walk_end)
{
    struct pm_scan_arg arg = {0};
    arg.size = sizeof arg;
    arg.start = start;
    arg.end = end;
    arg.vec = (uintptr_t)vec;
    arg.vec_len = vec_len;
    arg.category_mask = PAGE_IS_WRITTEN;
    arg.return_mask = PAGE_IS_WRITTEN;
    const long found = ioctl(pagemap, PAGEMAP_SCAN, &arg);
    *walk_end = (uintptr_t)arg.walk_end;
    return found;
}

static bool write_protect(int uffd, const uint8_t *ram, size_t size)
{
    struct uffdio_writeprotect wp = {0};
    wp.range.start = (uintptr_t)ram;
    wp.range.len = size;
    wp.mode = UFFDIO_WRITEPROTECT_MODE_WP;
    return ioctl(uffd, UFFDIO_WRITEPROTECT, &wp) == 0;
}

/* A userfaultfd with async write-protect armed over the block, or -1. */
static int open_tracking(uint8_t *ram, size_t size)
{
    if (size % PAGE != 0u || sysconf(_SC_PAGESIZE) != (long)PAGE) return -1;
    const int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap < 0) return -1;
    struct page_region probe;
    uintptr_t walk_end;
    const bool scans = scan_written(pagemap, (uintptr_t)ram, (uintptr_t)ram + size, &probe, 1u, &walk_end) >= 0;
    close(pagemap);
    if (!scans) return -1;
    int flags = O_CLOEXEC | O_NONBLOCK;
#ifdef UFFD_USER_MODE_ONLY
    flags |= UFFD_USER_MODE_ONLY; /* no privilege needed when vm.unprivileged_userfaultfd is 0 */
#endif
    const int uffd = (int)syscall(SYS_userfaultfd, flags);
    if (uffd < 0) return -1;
    struct uffdio_api api = {0};
    api.api = UFFD_API;
    api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
    struct uffdio_register reg = {0};
    reg.range.start = (uintptr_t)ram;
    reg.range.len = size;
    reg.mode = UFFDIO_REGISTER_MODE_WP;
    if (ioctl(uffd, UFFDIO_API, &api) == 0 && ioctl(uffd, UFFDIO_REGISTER, &reg) == 0 &&
        write_protect(uffd, ram, size)) {
        return uffd;
    }
    close(uffd);
    return -1;
}
#endif


uint8_t *recomp_guest_ram_allocate(size_t size, bool *write_watch)
{
#ifdef _WIN32
    *write_watch = true;
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
#else
    *write_watch = false;
#ifdef RECOMP_LINUX_WRITE_WATCH
    int slot = -1;
    for (int i = 0; slot < 0 && i < RAM_SLOTS; ++i) {
        if (ram_slots[i].base == NULL) slot = i;
    }
    if (slot >= 0 && size != 0u) {
        void *block = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (block == MAP_FAILED) return NULL;
        ram_slots[slot].base = block;
        ram_slots[slot].size = size;
        ram_slots[slot].uffd = open_tracking(block, size); /* -1: compare every page */
        *write_watch = ram_slots[slot].uffd >= 0;
        return block;
    }
#endif
    return calloc(size, 1u);
#endif
}

void recomp_guest_ram_free(uint8_t *ram)
{
#ifdef _WIN32
    if (ram != NULL) VirtualFree(ram, 0u, MEM_RELEASE);
#else
#ifdef RECOMP_LINUX_WRITE_WATCH
    const int slot = ram_slot(ram);
    if (slot >= 0) {
        if (ram_slots[slot].uffd >= 0) close(ram_slots[slot].uffd);
        munmap(ram, ram_slots[slot].size);
        memset(&ram_slots[slot], 0, sizeof ram_slots[slot]);
        return;
    }
#endif
    free(ram);
#endif
}

static void reset_tracking(RecompGuestSnapshots *s)
{
#ifdef _WIN32
    if (s->write_watch) ResetWriteWatch(s->ram, s->size);
#elif defined(RECOMP_LINUX_WRITE_WATCH)
    /* Init only enables write_watch for a block with a slot, and the caller
       owns the block until it frees it. */
    if (s->write_watch) {
        const int slot = ram_slot(s->ram);
        if (slot >= 0 && ram_slots[slot].uffd >= 0) (void)write_protect(ram_slots[slot].uffd, s->ram, s->size);
    }
#else
    (void)s;
#endif
}

/* Counts the pages that may differ from the shadow: those written since
   tracking last restarted, else every page. Returns SIZE_MAX on failure. */
static size_t candidates(RecompGuestSnapshots *s, bool *watched)
{
    /* shortcut: without write watch (Windows, or Linux before 6.7) every page
       is compared with the shadow, a few ms per 64 MB save. */
    *watched = false; /* only write watch fills watch_addresses */
#ifdef _WIN32
    if (s->write_watch) {
        ULONG_PTR found = s->size / PAGE;
        DWORD granularity = 0u;
        if (GetWriteWatch(0u, s->ram, s->size, s->watch_addresses, &found, &granularity) != 0u ||
            granularity != PAGE) {
            return SIZE_MAX;
        }
        *watched = true;
        return found;
    }
#elif defined(RECOMP_LINUX_WRITE_WATCH)
    if (s->write_watch) {
        struct page_region vec[256];
        const uintptr_t end = (uintptr_t)s->ram + s->size;
        uintptr_t start = (uintptr_t)s->ram;
        size_t found = 0u;
        while (start < end) {
            uintptr_t walk_end;
            const long regions = scan_written(s->pagemap_fd, start, end, vec, sizeof vec / sizeof *vec, &walk_end);
            if (regions < 0 || walk_end <= start || walk_end > end) return SIZE_MAX;
            for (long i = 0; i < regions; ++i) {
                for (uint64_t page = vec[i].start; page < vec[i].end && found < s->size / PAGE; page += PAGE) {
                    s->watch_addresses[found++] = (void *)(uintptr_t)page;
                }
            }
            start = walk_end;
        }
        *watched = true;
        return found;
    }
#endif
    return s->size / PAGE;
}

static size_t candidate_page(const RecompGuestSnapshots *s, bool watched, size_t i)
{
    return watched ? (size_t)((uint8_t *)s->watch_addresses[i] - s->ram) / PAGE : i;
}

/* Tracking starts again only once its list is mostly pages that no longer
   change. After a reset the first write to each page faults, about 0.7 us:
   0.17 ms for a fight frame's 260 pages, against 0.1 us to compare one.
   Callers stop every writer, so no write falls between a compare and this. */
static void retrack(RecompGuestSnapshots *s, bool watched, size_t written, size_t changed)
{
    if (watched && written > 2u * changed + 64u) reset_tracking(s);
}

/* A page whose shadow changed is hashed again at the next recomp_snapshots_hash. */
static void hash_stale(RecompGuestSnapshots *s, size_t page)
{
    if (s->hash_stale != NULL) s->hash_stale[page / 8u] |= (uint8_t)(1u << (page % 8u));
}

bool recomp_snapshots_init(RecompGuestSnapshots *s, uint8_t *ram, size_t size,
    bool write_watch, size_t slot_count)
{
    memset(s, 0, sizeof *s);
    if (ram == NULL || size == 0u || size % PAGE != 0u || size / PAGE > UINT32_MAX ||
        slot_count == 0u) {
        return false;
    }
    const size_t page_count = size / PAGE;
    s->ram = ram;
    s->size = size;
#ifdef _WIN32
    s->write_watch = write_watch;
#elif defined(RECOMP_LINUX_WRITE_WATCH)
    /* Only a block from recomp_guest_ram_allocate with tracking is watched. */
    const int slot = write_watch ? ram_slot(ram) : -1;
    if (slot >= 0 && ram_slots[slot].uffd >= 0 && ram_slots[slot].size == size) {
        s->pagemap_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        s->write_watch = s->pagemap_fd >= 0;
    }
#endif
    write_watch = s->write_watch; /* only a watched block fills watch_addresses */
    s->slot_count = slot_count;
    s->newest = slot_count - 1u;
    s->shadow = malloc(size);
    s->records = calloc(slot_count, sizeof *s->records);
    s->restored = malloc((page_count + 7u) / 8u);
    if (write_watch) s->watch_addresses = malloc(page_count * sizeof *s->watch_addresses);
    if (s->shadow == NULL || s->records == NULL || s->restored == NULL ||
        (write_watch && s->watch_addresses == NULL)) {
        recomp_snapshots_free(s);
        return false;
    }
    /* Reset before copying: a write in between is only reported, never lost. */
    reset_tracking(s);
    memcpy(s->shadow, ram, size);
    return true;
}

static bool reserve(RecompSnapshotRecord *record, size_t count)
{
    if (count <= record->capacity) return true;
    uint32_t *pages = realloc(record->pages, count * sizeof *pages);
    if (pages == NULL) return false;
    record->pages = pages;
    uint8_t *data = realloc(record->data, count * PAGE);
    if (data == NULL) return false;
    record->data = data;
    record->capacity = count;
    return true;
}

bool recomp_snapshots_save(RecompGuestSnapshots *s)
{
    bool watched;
    const size_t written = candidates(s, &watched);
    const size_t next = (s->newest + 1u) % s->slot_count;
    RecompSnapshotRecord *record = &s->records[next];
    size_t count = 0u;
    bool ok = written != SIZE_MAX;
    /* Each changed page is compared once, then its old bytes go to the record
       and its new ones to the shadow. */
    for (size_t i = 0u; ok && i < written; ++i) {
        const size_t page = candidate_page(s, watched, i);
        const size_t offset = page * PAGE;
        if (memcmp(s->ram + offset, s->shadow + offset, PAGE) == 0) continue;
        ok = count < record->capacity || reserve(record, record->capacity != 0u ? 2u * record->capacity : 64u);
        if (!ok) break;
        record->pages[count] = (uint32_t)page;
        memcpy(record->data + count * PAGE, s->shadow + offset, PAGE);
        memcpy(s->shadow + offset, s->ram + offset, PAGE);
        hash_stale(s, page);
        ++count;
    }
    if (!ok) {
        s->depth = 0u;
        reset_tracking(s);
        memcpy(s->shadow, s->ram, s->size);
        if (s->hash_stale != NULL) memset(s->hash_stale, 0xff, (s->size / PAGE + 7u) / 8u);
        return false;
    }
    record->count = count;
    retrack(s, watched, written, count);
    s->newest = next;
    if (s->depth < s->slot_count) ++s->depth;
    return true;
}

bool recomp_snapshots_load(RecompGuestSnapshots *s, size_t back)
{
    if (back > s->depth) return false;
    /* Read before any write below, which tracking would count as the game's. */
    bool watched;
    const size_t written = candidates(s, &watched);
    if (written == SIZE_MAX) return false;
    /* A page takes its value from the oldest undone record that holds it, else
       from the shadow. Walking oldest first writes each page once; a fight
       writes most of the same pages every frame. */
    size_t changed = 0u;
    memset(s->restored, 0, (s->size / PAGE + 7u) / 8u);
    for (size_t step = back; step-- > 0u;) {
        RecompSnapshotRecord *record = &s->records[(s->newest + s->slot_count - step) % s->slot_count];
        for (size_t i = 0u; i < record->count; ++i) {
            const uint32_t page = record->pages[i];
            if ((s->restored[page / 8u] & (1u << (page % 8u))) != 0u) continue;
            s->restored[page / 8u] |= (uint8_t)(1u << (page % 8u));
            const size_t offset = (size_t)page * PAGE;
            memcpy(s->ram + offset, record->data + i * PAGE, PAGE);
            memcpy(s->shadow + offset, record->data + i * PAGE, PAGE);
            hash_stale(s, page);
            ++changed;
        }
        record->count = 0u;
    }
    /* Pages the records restored need no compare; the rest go back to the shadow. */
    for (size_t i = 0u; i < written; ++i) {
        const size_t page = candidate_page(s, watched, i);
        if ((s->restored[page / 8u] & (1u << (page % 8u))) != 0u) continue;
        const size_t offset = page * PAGE;
        if (memcmp(s->ram + offset, s->shadow + offset, PAGE) == 0) continue;
        memcpy(s->ram + offset, s->shadow + offset, PAGE);
        ++changed;
    }
    /* Reset only after the restore's own writes, or they would be tracked. */
    retrack(s, watched, written, changed);
    s->newest = (s->newest + s->slot_count - back) % s->slot_count;
    s->depth -= back;
    /* The restore's own writes leave RAM equal to the shadow, so the next save drops them. */
    return true;
}

static uint64_t rotl(uint64_t x, unsigned r) { return x << r | x >> (64u - r); }

/* Eight multiply-rotate lanes, seeded with the page's index so equal pages
   at different addresses differ; about 20 GB/s on a cached page. */
static uint64_t page_hash(const uint8_t *data, uint64_t seed)
{
    const uint64_t k1 = 0x9e3779b185ebca87u, k2 = 0xc2b2ae3d27d4eb4fu;
    uint64_t lane[8];
    for (unsigned j = 0u; j < 8u; ++j) lane[j] = seed + j * k2;
    for (size_t i = 0u; i < PAGE; i += 64u) {
        for (unsigned j = 0u; j < 8u; ++j) {
            uint64_t word;
            memcpy(&word, data + i + 8u * j, sizeof word);
            lane[j] = rotl((lane[j] ^ word) * k1, 29u);
        }
    }
    uint64_t h = 0u;
    for (unsigned j = 0u; j < 8u; ++j) h = (h ^ lane[j]) * k2;
    h ^= h >> 33;
    h *= k1;
    return h ^ h >> 29;
}

/* Hashes one page of the shadow, with the stored ranges read as zero, into the sum. */
static void rehash_page(RecompGuestSnapshots *s, size_t page)
{
    const size_t offset = page * PAGE;
    const uint8_t *data = s->shadow + offset;
    uint8_t masked[PAGE];
    for (size_t i = 0u; i < s->hash_ignored_count; ++i) {
        const RecompRamRange *range = &s->hash_ignored[i];
        const size_t start = range->start > offset ? range->start : offset;
        const size_t stop = range->stop < offset + PAGE ? range->stop : offset + PAGE;
        if (start >= stop) continue;
        if (stop - start == PAGE) {
            data = NULL; /* wholly ignored: a constant 0, so moving stacks cost little */
            break;
        }
        if (data != masked) {
            memcpy(masked, data, PAGE);
            data = masked;
        }
        memset(masked + (start - offset), 0, stop - start);
    }
    const uint64_t h = data != NULL ? page_hash(data, page) : 0u;
    s->hash += h - s->page_hashes[page];
    s->page_hashes[page] = h;
}

static void rehash_all(RecompGuestSnapshots *s)
{
    for (size_t page = 0u; page < s->size / PAGE; ++page) rehash_page(s, page);
    memset(s->hash_stale, 0, (s->size / PAGE + 7u) / 8u);
}

static void rehash_stale(RecompGuestSnapshots *s)
{
    for (size_t byte = 0u; byte < (s->size / PAGE + 7u) / 8u; ++byte) {
        /* The last byte's bits past the final page are padding, which a failed save sets. */
        for (unsigned bit = 0u; s->hash_stale[byte] != 0u && bit < 8u && byte * 8u + bit < s->size / PAGE; ++bit) {
            if ((s->hash_stale[byte] & (1u << bit)) != 0u) rehash_page(s, byte * 8u + bit);
        }
        s->hash_stale[byte] = 0u;
    }
}

static void rehash_ranges(RecompGuestSnapshots *s, const RecompRamRange *ranges, size_t count)
{
    for (size_t i = 0u; i < count; ++i)
        for (size_t page = ranges[i].start / PAGE; page < s->size / PAGE && page * PAGE < ranges[i].stop; ++page)
            rehash_page(s, page);
}

bool recomp_snapshots_hash(RecompGuestSnapshots *s, const RecompRamRange *ignored, size_t count, uint64_t *hash)
{
    if (count > RECOMP_SNAPSHOT_HASH_RANGES) return false;
    const bool moved = count != s->hash_ignored_count ||
        (count != 0u && memcmp(ignored, s->hash_ignored, count * sizeof *ignored) != 0);
    RecompRamRange old[RECOMP_SNAPSHOT_HASH_RANGES];
    const size_t old_count = s->hash_ignored_count;
    if (old_count != 0u) memcpy(old, s->hash_ignored, old_count * sizeof *old);
    if (count != 0u) memcpy(s->hash_ignored, ignored, count * sizeof *ignored);
    s->hash_ignored_count = count;
    if (s->page_hashes == NULL) {
        s->page_hashes = calloc(s->size / PAGE, sizeof *s->page_hashes);
        s->hash_stale = malloc((s->size / PAGE + 7u) / 8u);
        if (s->page_hashes == NULL || s->hash_stale == NULL) {
            free(s->page_hashes);
            free(s->hash_stale);
            s->page_hashes = NULL;
            s->hash_stale = NULL;
            return false;
        }
        s->hash = 0u;
        rehash_all(s);
    } else {
        rehash_stale(s);
        if (moved) {
            /* A range that moved changes the mask of pages no save touched. */
            rehash_ranges(s, old, old_count);
            rehash_ranges(s, ignored, count);
        }
    }
    *hash = s->hash;
    return true;
}

bool recomp_snapshots_hash_ranges(const uint8_t *ram, size_t size, const RecompRamRange *kept,
    size_t kept_count, const RecompRamRange *ignored, size_t ignored_count, uint64_t *hash)
{
    if (ram == NULL || hash == NULL) return false;
    uint64_t sum = 0u;
    size_t next = 0u; /* the first page not yet hashed; kept is sorted */
    for (size_t k = 0u; k < kept_count; ++k) {
        if (kept[k].start >= kept[k].stop) continue;
        if (kept[k].stop > size) return false;
        for (size_t page = kept[k].start / PAGE > next ? kept[k].start / PAGE : next;
             page * PAGE < kept[k].stop; ++page) {
            next = page + 1u;
            const size_t offset = page * PAGE;
            bool whole = false;
            for (size_t i = 0u; i < ignored_count && !whole; ++i)
                whole = ignored[i].start <= offset && ignored[i].stop >= offset + PAGE;
            if (whole) continue; /* a constant 0, as in rehash_page */
            uint8_t masked[PAGE] = {0};
            for (size_t i = 0u; i < kept_count; ++i) {
                const size_t start = kept[i].start > offset ? kept[i].start : offset;
                const size_t stop = kept[i].stop < offset + PAGE ? kept[i].stop : offset + PAGE;
                if (start < stop) memcpy(masked + (start - offset), ram + start, stop - start);
            }
            for (size_t i = 0u; i < ignored_count; ++i) {
                const size_t start = ignored[i].start > offset ? ignored[i].start : offset;
                const size_t stop = ignored[i].stop < offset + PAGE ? ignored[i].stop : offset + PAGE;
                if (start < stop) memset(masked + (start - offset), 0, stop - start);
            }
            sum += page_hash(masked, page);
        }
    }
    *hash = sum;
    return true;
}

void recomp_snapshots_reset(RecompGuestSnapshots *s)
{
    for (size_t i = 0u; i < s->slot_count; ++i) s->records[i].count = 0u;
    s->newest = s->slot_count - 1u;
    s->depth = 0u;
    /* Reset before copying: a write in between is only reported, never lost. */
    reset_tracking(s);
    memcpy(s->shadow, s->ram, s->size);
    /* The page hashes belong to the old shadow. */
    free(s->page_hashes);
    free(s->hash_stale);
    s->page_hashes = NULL;
    s->hash_stale = NULL;
    s->hash = 0u;
    s->hash_ignored_count = 0u;
}

void recomp_snapshots_free(RecompGuestSnapshots *s)
{
    if (s->records != NULL) {
        for (size_t i = 0u; i < s->slot_count; ++i) {
            free(s->records[i].pages);
            free(s->records[i].data);
        }
    }
#ifdef RECOMP_LINUX_WRITE_WATCH
    if (s->write_watch) close(s->pagemap_fd);
#endif
    free(s->records);
    free(s->shadow);
    free(s->restored);
    free(s->watch_addresses);
    free(s->page_hashes);
    free(s->hash_stale);
    memset(s, 0, sizeof *s);
}
