/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_ED25519_H
#define DOA2U_RECOMP_ED25519_H

/* Ed25519 (RFC 8032, section 5.1) and the SHA-512 it is built on, with no
   other dependency. The Live client signs its ED_LOGON with it and checks the
   matchmaker's signed ED_NONCE (live_client.c, tools/ed25519.py). Verification
   is strict: S must be below the group order and the public key a canonical,
   non-small-order point encoding, so a signature has one valid form. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RECOMP_ED25519_SEED_BYTES = 32, /* RFC 8032's private key */
    RECOMP_ED25519_KEY_BYTES = 32,
    RECOMP_ED25519_SIGNATURE_BYTES = 64,
    RECOMP_SHA512_BYTES = 64,
};

void recomp_sha512(const uint8_t *bytes, size_t size, uint8_t digest[RECOMP_SHA512_BYTES]);

void recomp_ed25519_public_key(const uint8_t seed[RECOMP_ED25519_SEED_BYTES], uint8_t key[RECOMP_ED25519_KEY_BYTES]);
void recomp_ed25519_sign(const uint8_t seed[RECOMP_ED25519_SEED_BYTES], const uint8_t *message, size_t size,
    uint8_t signature[RECOMP_ED25519_SIGNATURE_BYTES]);
bool recomp_ed25519_verify(const uint8_t key[RECOMP_ED25519_KEY_BYTES], const uint8_t *message, size_t size,
    const uint8_t signature[RECOMP_ED25519_SIGNATURE_BYTES]);

#ifdef __cplusplus
}
#endif

#endif
