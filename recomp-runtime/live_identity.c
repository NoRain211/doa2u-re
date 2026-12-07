/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_identity.h"

#include "ed25519.h"
#include "platform_random.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* The runtime's SHA-256 (xbe/sha.cpp) as a raw digest; false when the host
   could not make one, which is reported here rather than thrown into C. */
bool doaxbv_sha256_digest(const uint8_t *bytes, size_t size, uint8_t digest[32]);

static const char identity_file[] = "live-identity.bin";
static const char servers_suffix[] = ".servers.txt";
static const char proof_prefix[] = "doa2u-live";
static const char ed_prefix[] = "doa2u-live-ed25519";
static const char ed_xuid_prefix[] = "doa2u-ed25519-xuid";

/* 0x0009 over a digest's first six bytes as a big-endian 48-bit number. */
static uint64_t xuid_of_digest(const uint8_t digest[32])
{
    return (uint64_t)RECOMP_LIVE_XUID_TYPE << 48 |
        (uint64_t)digest[0] << 40 | (uint64_t)digest[1] << 32 | (uint64_t)digest[2] << 24 |
        (uint64_t)digest[3] << 16 | (uint64_t)digest[4] << 8 | digest[5];
}

/* SHA-256(tag || bytes), wiping the temporary buffer so secret material is not left on the stack. */
static bool sha256_tagged(const char *tag, const uint8_t *bytes, size_t size, uint8_t digest[32])
{
    uint8_t buffer[64];
    const size_t tag_len = strlen(tag);
    if (tag_len + size > sizeof buffer) return false;
    memcpy(buffer, tag, tag_len);
    memcpy(buffer + tag_len, bytes, size);
    const bool ok = doaxbv_sha256_digest(buffer, tag_len + size, digest);
    volatile uint8_t *at = buffer;
    for (size_t i = 0u; i < tag_len + size; ++i) at[i] = 0u;
    return ok;
}

/* Creates a new file only, readable by the player alone: the secret is the
   whole account, and a name already taken, by a file or by a symlink, belongs
   to somebody else and is never written through. */
static int create_exclusive(const char *path)
{
#ifdef _WIN32
    return _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    return open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
#endif
}

#ifndef _WIN32
/* Makes a rename into the file's folder last; a folder that cannot be opened is left as it is. */
static void sync_folder(const char *path)
{
    char folder[RECOMP_LIVE_IDENTITY_PATH_BYTES];
    const char *slash = strrchr(path, '/');
    if (slash == NULL) snprintf(folder, sizeof folder, ".");
    else snprintf(folder, sizeof folder, "%.*s", slash == path ? 1 : (int)(slash - path), path);
    const int fd = open(folder, O_RDONLY);
    if (fd < 0) return;
    (void)fsync(fd);
    close(fd);
}
#endif

/* Writes a whole file under a temporary name and renames it into place, so a
   reader sees the old file or the new one. The secret is only ever made new;
   the server list is replaced, which a Windows rename does not do. */
static bool write_file(const char *path, const void *bytes, size_t size, bool replace)
{
    char temporary[RECOMP_LIVE_IDENTITY_PATH_BYTES + 8];
    const int needed = snprintf(temporary, sizeof temporary, "%s.tmp", path);
    if (needed < 0 || (size_t)needed >= sizeof temporary) return false;
    int fd = create_exclusive(temporary);
    if (fd < 0 && errno == EEXIST) {
        /* A run killed between its create and its rename leaves this name
           behind. Removing it drops the name itself, so a planted symlink goes
           and its target stays, and the create is exclusive again: one
           interrupted save cannot keep Live unavailable for good. */
        remove(temporary);
        fd = create_exclusive(temporary);
    }
    if (fd < 0) return false;
#ifdef _WIN32
    FILE *file = _fdopen(fd, "wb");
#else
    FILE *file = fdopen(fd, "wb");
#endif
    if (file == NULL) {
#ifdef _WIN32
        _close(fd);
#else
        close(fd);
#endif
        remove(temporary);
        return false;
    }
    /* On disk before the rename: after a power loss the new name could
       otherwise hold an empty file, and an empty server list lets a forged
       NONCE have the proof again. */
    bool written = fwrite(bytes, 1, size, file) == size && fflush(file) == 0;
#ifdef _WIN32
    written = written && _commit(_fileno(file)) == 0;
#else
    written = written && fsync(fileno(file)) == 0;
#endif
    const bool closed = fclose(file) == 0;
#ifdef _WIN32
    /* Write-through returns once the rename is on disk, as sync_folder does
       below; without REPLACE_EXISTING it fails on a name taken, as rename does. */
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0u);
    const bool moved = written && closed && MoveFileExA(temporary, path, flags) != 0;
#else
    (void)replace;
    const bool moved = written && closed && rename(temporary, path) == 0;
    if (moved) sync_folder(path);
#endif
    if (!moved) remove(temporary);
    return moved;
}

bool recomp_live_identity_from_secret(const uint8_t secret[RECOMP_LIVE_IDENTITY_SECRET_BYTES],
    RecompLiveIdentity *identity)
{
    uint8_t ed_digest[32];
    identity->servers[0] = '\0';
    memcpy(identity->secret, secret, RECOMP_LIVE_IDENTITY_SECRET_BYTES);
    /* The XUID is derived from the proof the server checks, not from the
       secret, and only the first six bytes of SHA-256(proof) reach it, so the
       proof itself is not published: the type in the high 16 bits, then those
       bytes as a big-endian 48-bit number. A server can reject a LOGON whose
       XUID does not match its proof. That hash is also the key: the server
       keeps it from the proof that registered the XUID, and this side never
       sends it. */
    if (!sha256_tagged(proof_prefix, secret, RECOMP_LIVE_IDENTITY_SECRET_BYTES, identity->proof) ||
        !doaxbv_sha256_digest(identity->proof, RECOMP_LIVE_IDENTITY_PROOF_BYTES, identity->key) ||
        !sha256_tagged(ed_prefix, secret, RECOMP_LIVE_IDENTITY_SECRET_BYTES, identity->ed_seed)) {
        /* Without a digest there is no account to publish: an empty identity
           makes the load fail instead of sending proof the server cannot
           check. */
        memset(identity, 0, sizeof *identity);
        return false;
    }
    identity->xuid = xuid_of_digest(identity->key);
    /* The Ed25519 XUID is domain-separated from the HMAC proof hash, so
       sending a public key on the wire never lets someone register that key as
       an HMAC proof and claim the same XUID. */
    recomp_ed25519_public_key(identity->ed_seed, identity->ed_key);
    if (!sha256_tagged(ed_xuid_prefix, identity->ed_key, RECOMP_LIVE_ED_KEY_BYTES, ed_digest)) {
        memset(identity, 0, sizeof *identity);
        return false;
    }
    identity->ed_xuid = xuid_of_digest(ed_digest);
    return true;
}

bool recomp_live_hmac(const uint8_t key[RECOMP_LIVE_IDENTITY_KEY_BYTES], const uint8_t *message, size_t size,
    uint8_t mac[RECOMP_LIVE_HMAC_BYTES])
{
    enum { BLOCK = 64 }; /* SHA-256's; the key is shorter, so it is padded with zeros, not hashed */
    uint8_t inner[BLOCK + RECOMP_LIVE_HMAC_MESSAGE_BYTES], outer[BLOCK + 32];
    if (message == NULL || size > RECOMP_LIVE_HMAC_MESSAGE_BYTES) return false;
    for (unsigned i = 0u; i < BLOCK; ++i) {
        const uint8_t byte = i < RECOMP_LIVE_IDENTITY_KEY_BYTES ? key[i] : 0u;
        inner[i] = byte ^ 0x36u;
        outer[i] = byte ^ 0x5cu;
    }
    memcpy(inner + BLOCK, message, size);
    return doaxbv_sha256_digest(inner, BLOCK + size, outer + BLOCK) &&
        doaxbv_sha256_digest(outer, sizeof outer, mac);
}

bool recomp_live_identity_load(const char *storage, RecompLiveIdentity *identity)
{
    if (identity == NULL) return false;
    memset(identity, 0, sizeof *identity);
    char path[RECOMP_LIVE_IDENTITY_PATH_BYTES], servers[RECOMP_LIVE_IDENTITY_PATH_BYTES];
    const char *override = getenv("RECOMP_LIVE_IDENTITY");
    if (override != NULL && override[0] != '\0') {
        const int needed = snprintf(path, sizeof path, "%s", override);
        if (needed < 0 || (size_t)needed >= sizeof path) return false;
    } else {
        if (storage == NULL || storage[0] == '\0') return false;
        const int needed = snprintf(path, sizeof path, "%s/%s", storage, identity_file);
        if (needed < 0 || (size_t)needed >= sizeof path) return false;
    }
    const int listed = snprintf(servers, sizeof servers, "%s%s", path, servers_suffix);
    if (listed < 0 || (size_t)listed >= sizeof servers) return false;
    uint8_t secret[RECOMP_LIVE_IDENTITY_SECRET_BYTES];
    FILE *file = fopen(path, "rb");
    if (file != NULL) {
        const size_t got = fread(secret, 1, sizeof secret, file);
        const int extra = fgetc(file);
        fclose(file);
        if (got != sizeof secret || extra != EOF) return false; /* a damaged file is not replaced */
    } else if (errno != ENOENT || !recomp_platform_random_bytes(secret, sizeof secret) || !write_file(path, secret, sizeof secret, false)) {
        /* Only a missing file is a first use: one that is there but cannot be
           opened (permissions, a sharing lock) keeps its account. */
        return false;
    } else {
        /* A list left by the account this one replaces would keep the new
           account from registering with those servers. */
        remove(servers);
    }
    if (!recomp_live_identity_from_secret(secret, identity)) return false;
    memcpy(identity->servers, servers, (size_t)listed + 1u);
    return true;
}

/* Whether the list names the server: 1, 0, or -1 for a list that is there but cannot be read. */
static int listed_server(const RecompLiveIdentity *identity, const char *server)
{
    char line[512];
    bool known = false;
    FILE *file = fopen(identity->servers, "rb");
    if (file == NULL) return errno == ENOENT ? 0 : -1;
    while (!known && fgets(line, sizeof line, file) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        known = strcmp(line, server) == 0;
    }
    const bool failed = ferror(file) != 0;
    fclose(file);
    return known ? 1 : failed ? -1 : 0;
}

bool recomp_live_identity_knows_server(const RecompLiveIdentity *identity, const char *server)
{
    if (identity == NULL || server == NULL || server[0] == '\0' || identity->servers[0] == '\0') return false;
    return listed_server(identity, server) != 0; /* an unreadable list may name it, so the proof stays here */
}

/* Adds a line to the list, replacing the file whole as the secret is written. */
static bool append_line(const RecompLiveIdentity *identity, const char *line)
{
    /* shortcut: a list over 4 KB (some 150 servers) takes no more, raise it when a player has that many */
    char text[4096];
    size_t size = 0u;
    FILE *file = fopen(identity->servers, "rb");
    if (file != NULL) {
        size = fread(text, 1, sizeof text - 1u, file);
        const bool failed = ferror(file) != 0;
        fclose(file);
        if (failed) return false;
    } else if (errno != ENOENT) {
        return false; /* readable a moment ago: still never written over unread */
    }
    if (size != 0u && text[size - 1u] != '\n') text[size++] = '\n'; /* a last line someone left open */
    const int needed = snprintf(text + size, sizeof text - size, "%s\n", line);
    if (needed < 0 || (size_t)needed >= sizeof text - size) return false;
    return write_file(identity->servers, text, size + (size_t)needed, true);
}

bool recomp_live_identity_remember_server(const RecompLiveIdentity *identity, const char *server)
{
    if (identity == NULL || server == NULL || server[0] == '\0' || identity->servers[0] == '\0') return true;
    const int listed = listed_server(identity, server);
    if (listed != 0) return listed > 0; /* unreadable: writing now would drop the servers it names */
    return append_line(identity, server);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int recomp_live_identity_server_key(const RecompLiveIdentity *identity, const char *server,
    uint8_t key[RECOMP_LIVE_ED_KEY_BYTES])
{
    char line[512];
    if (identity == NULL || server == NULL || server[0] == '\0' || identity->servers[0] == '\0') return 0;
    FILE *file = fopen(identity->servers, "rb");
    if (file == NULL) return errno == ENOENT ? 0 : -1;
    const size_t named = strlen(server);
    int found = 0;
    while (found == 0 && fgets(line, sizeof line, file) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        /* "host:port " then the key; a line that is not that pins nothing. */
        if (strncmp(line, server, named) != 0 || line[named] != ' ' || strlen(line + named + 1u) != 64u) continue;
        found = 1;
        for (unsigned i = 0u; i < RECOMP_LIVE_ED_KEY_BYTES && found != 0; ++i) {
            const int high = hex_value(line[named + 1u + 2u * i]), low = hex_value(line[named + 2u + 2u * i]);
            if (high < 0 || low < 0) found = 0;
            else key[i] = (uint8_t)(high << 4 | low);
        }
    }
    const bool failed = ferror(file) != 0;
    fclose(file);
    return found != 0 ? 1 : failed ? -1 : 0;
}

bool recomp_live_identity_pin_server(const RecompLiveIdentity *identity, const char *server,
    const uint8_t key[RECOMP_LIVE_ED_KEY_BYTES])
{
    char line[600];
    uint8_t pinned[RECOMP_LIVE_ED_KEY_BYTES];
    if (identity == NULL || server == NULL || server[0] == '\0' || identity->servers[0] == '\0') return true;
    const int listed = recomp_live_identity_server_key(identity, server, pinned);
    if (listed < 0) return false; /* unreadable: writing now would drop the servers it names */
    if (listed > 0) return memcmp(pinned, key, sizeof pinned) == 0;
    int at = snprintf(line, sizeof line, "%s ", server);
    if (at < 0 || (size_t)at + 2u * RECOMP_LIVE_ED_KEY_BYTES >= sizeof line) return false;
    for (unsigned i = 0u; i < RECOMP_LIVE_ED_KEY_BYTES; ++i)
        at += snprintf(line + at, sizeof line - (size_t)at, "%02x", key[i]);
    return append_line(identity, line);
}
