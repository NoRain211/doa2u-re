/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Synthetic test for live_identity.c: the secret file keeps the same account
   across launches, and a name left in the storage folder is never written
   through. A run killed between its create and its rename leaves
   live-identity.bin.tmp behind, and a program on the machine can plant a link
   there; neither may keep Live unavailable or hand the secret to the target. */

#include "live_identity.h"
#include "ed25519.h"
#include "platform_random.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int failures;

static void check(const char *name, bool passed)
{
    if (!passed) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

/* A file's size, or -1 when no file is reached by that name. */
static long file_size(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) return -1;
    const long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    fclose(file);
    return size;
}

static bool write_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    if (file == NULL) return false;
    const bool written = fputs(text, file) >= 0;
    return fclose(file) == 0 && written;
}

/* Reads up to capacity - 1 bytes, zero padding the rest; -1 when no file is
   reached by that name. */
static long read_file(const char *path, char *text, size_t capacity)
{
    memset(text, 0, capacity);
    FILE *file = fopen(path, "rb");
    if (file == NULL) return -1;
    const size_t got = fread(text, 1, capacity - 1u, file);
    fclose(file);
    return (long)got;
}

static bool make_folder(const char *path)
{
#ifdef _WIN32
    return _mkdir(path) == 0;
#else
    return mkdir(path, 0700) == 0;
#endif
}

static void remove_folder(const char *path)
{
#ifdef _WIN32
    _rmdir(path);
#else
    rmdir(path);
#endif
}

/* A link at the temporary name, as another program could leave one. False when
   this host may not make one: Windows needs the privilege or developer mode. */
static bool plant_link(const char *path, const char *target)
{
    remove(path);
#ifdef _WIN32
    return CreateSymbolicLinkA(path, target, 0x2u) != 0;
#else
    return symlink(target, path) == 0;
#endif
}

/* A storage folder of this test's own, so a parallel run does not share it. */
static bool make_storage(char *path, size_t capacity)
{
#ifdef _WIN32
    char directory[MAX_PATH];
    if (GetTempPathA(MAX_PATH, directory) == 0u) return false;
    const int needed = snprintf(path, capacity, "%srecomp-live-identity-%lu",
        directory, (unsigned long)GetCurrentProcessId());
#else
    const char *directory = getenv("TMPDIR");
    if (directory == NULL || directory[0] == '\0') directory = "/tmp";
    const int needed = snprintf(path, capacity, "%s/recomp-live-identity-%ld",
        directory, (long)getpid());
#endif
    if (needed < 0 || (size_t)needed >= capacity) return false;
    return make_folder(path);
}

int main(void)
{
    enum { PATH_BYTES = 1200 };
    char storage[PATH_BYTES], identity_path[PATH_BYTES], temporary[PATH_BYTES], victim[PATH_BYTES];
    /* The load takes RECOMP_LIVE_IDENTITY, when it names a file, in place of
       the storage folder. This test checks the storage folder, so the
       caller's choice is dropped here: the run never reads, writes or plants
       at the player's own path. An empty value is no override. */
#ifdef _WIN32
    _putenv_s("RECOMP_LIVE_IDENTITY", "");
#else
    unsetenv("RECOMP_LIVE_IDENTITY");
#endif
    if (!make_storage(storage, sizeof storage)) {
        fprintf(stderr, "FAIL live identity storage folder\n");
        return 1;
    }
    snprintf(identity_path, sizeof identity_path, "%s/%s", storage, "live-identity.bin");
    snprintf(temporary, sizeof temporary, "%s.tmp", identity_path);
    snprintf(victim, sizeof victim, "%s/%s", storage, "victim");

    /* A leftover temporary from a killed run: the next launch still makes the
       account, and the stale name is gone afterwards. */
    check("stale temporary", write_file(temporary, "cut short"));
    RecompLiveIdentity identity;
    check("first use after a stale temporary", recomp_live_identity_load(storage, &identity));
    check("the secret is written", file_size(identity_path) == RECOMP_LIVE_IDENTITY_SECRET_BYTES);
    check("the stale temporary is gone", file_size(temporary) < 0);
    check("the account has a type-9 XUID", (identity.xuid >> 48) == RECOMP_LIVE_XUID_TYPE);
    char stored[RECOMP_LIVE_IDENTITY_SECRET_BYTES + 1u];
    check("the file holds the secret", read_file(identity_path, stored, sizeof stored) ==
        RECOMP_LIVE_IDENTITY_SECRET_BYTES &&
        memcmp(stored, identity.secret, RECOMP_LIVE_IDENTITY_SECRET_BYTES) == 0);

    /* The same file gives the same account on the next launch. */
    RecompLiveIdentity again;
    check("second use", recomp_live_identity_load(storage, &again));
    check("the same account", again.xuid == identity.xuid &&
        memcmp(again.proof, identity.proof, sizeof again.proof) == 0);

    /* The Ed25519 account comes from the same secret: its XUID is the public
       key's, and the next launch gives the same one. */
    uint8_t ed_key[RECOMP_ED25519_KEY_BYTES];
    recomp_ed25519_public_key(identity.ed_seed, ed_key);
    check("the Ed25519 key is the seed's", memcmp(ed_key, identity.ed_key, sizeof ed_key) == 0);
    check("the Ed25519 account has a type-9 XUID of its own", (identity.ed_xuid >> 48) == RECOMP_LIVE_XUID_TYPE &&
        identity.ed_xuid != identity.xuid);
    check("the same Ed25519 account", again.ed_xuid == identity.ed_xuid &&
        memcmp(again.ed_key, identity.ed_key, sizeof again.ed_key) == 0);

    /* A server's pinned key shares the list with the HMAC account's lines,
       and a pin is never replaced by another key. */
    uint8_t pinned[RECOMP_LIVE_ED_KEY_BYTES], other[RECOMP_LIVE_ED_KEY_BYTES];
    memset(other, 0x11, sizeof other);
    check("no key is pinned at first", recomp_live_identity_server_key(&identity, "example.test:47700", pinned) == 0);
    check("an HMAC line pins no key", recomp_live_identity_remember_server(&identity, "example.test:47700") &&
        recomp_live_identity_server_key(&identity, "example.test:47700", pinned) == 0);
    check("a key is pinned", recomp_live_identity_pin_server(&identity, "example.test:47700", ed_key) &&
        recomp_live_identity_server_key(&identity, "example.test:47700", pinned) == 1 &&
        memcmp(pinned, ed_key, sizeof pinned) == 0);
    check("and the HMAC line stays", recomp_live_identity_knows_server(&identity, "example.test:47700"));
    check("the same pin again is kept", recomp_live_identity_pin_server(&identity, "example.test:47700", ed_key));
    check("another key is not pinned over it",
        !recomp_live_identity_pin_server(&identity, "example.test:47700", other) &&
        recomp_live_identity_server_key(&identity, "example.test:47700", pinned) == 1 &&
        memcmp(pinned, ed_key, sizeof pinned) == 0);
    check("a server named as a prefix pins nothing",
        recomp_live_identity_server_key(&identity, "example.test:4770", pinned) == 0);
    remove(identity.servers);

    /* The shared CSPRNG fills valid buffers, accepts length 0, and rejects NULL with length > 0. */
    uint8_t draw_a[16], draw_b[16];
    check("the shared CSPRNG fills and refuses as asked", recomp_platform_random_bytes(draw_a, sizeof draw_a) &&
        recomp_platform_random_bytes(draw_b, sizeof draw_b) &&
        recomp_platform_random_bytes(NULL, 0u) && !recomp_platform_random_bytes(NULL, 1u));
    remove(identity_path);
    RecompLiveIdentity fresh;
    check("a new file makes a new account", recomp_live_identity_load(storage, &fresh) &&
        memcmp(fresh.secret, identity.secret, sizeof fresh.secret) != 0 && fresh.xuid != identity.xuid);
    check("and a clean round trip", recomp_live_identity_load(storage, &again) && again.xuid == fresh.xuid &&
        file_size(temporary) < 0);

    /* A planted link is dropped as a name: the file it points at keeps its
       bytes, and the identity is made beside it. */
    check("victim", write_file(victim, "outside data"));
    remove(identity_path);
    /* Windows needs the privilege or developer mode to make a link. When the
       host refuses, only the stale-temporary case above has run, and the SKIP
       and PASS lines below say so. */
    const bool planted = plant_link(temporary, victim);
    if (planted) {
        RecompLiveIdentity through;
        check("first use beside a planted link", recomp_live_identity_load(storage, &through));
        char text[64];
        check("the link's target is untouched", read_file(victim, text, sizeof text) >= 0 &&
            strcmp(text, "outside data") == 0);
        check("the planted link is gone", file_size(temporary) < 0);
        check("the identity is made beside the link",
            file_size(identity_path) == RECOMP_LIVE_IDENTITY_SECRET_BYTES);
    } else {
        fprintf(stderr, "SKIP live identity planted link: this host cannot make one\n");
    }

    remove(identity_path);
    remove(temporary);
    remove(victim);
    remove_folder(storage);
    if (failures != 0) return 1;
    if (planted) {
        puts("PASS live identity keeps its account and clears a stale or planted temporary");
    } else {
        puts("PASS live identity keeps its account and clears a stale temporary");
    }
    return 0;
}
