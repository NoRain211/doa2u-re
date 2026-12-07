/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ed25519.c against RFC 8032 section 7.1 and FIPS 180-4's SHA-512, and the
   forgeries strict verification refuses: a changed message, R, S or key, a
   second encoding of S (S + L), and non-canonical or off-curve keys. */
#include "ed25519.h"

#include <stdio.h>
#include <string.h>

typedef struct Vector {
    const char *secret, *public_key, *message, *signature, *name;
} Vector;

/* RFC 8032 section 7.1, as printed there. */
static const Vector vectors[] = {
    {
        "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
        "",
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
        "1",
    },
    {
        "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
        "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
        "72",
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
        "2",
    },
    {
        "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
        "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
        "af82",
        "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
        "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
        "3",
    },
    {
        "f5e5767cf153319517630f226876b86c8160cc583bc013744c6bf255f5cc0ee5",
        "278117fc144c72340f67d0f2316e8386ceffbf2b2428c9c51fef7c597f1d426e",
        "08b8b2b733424243760fe426a4b54908632110a66c2f6591eabd3345e3e4eb98"
        "fa6e264bf09efe12ee50f8f54e9f77b1e355f6c50544e23fb1433ddf73be84d8"
        "79de7c0046dc4996d9e773f4bc9efe5738829adb26c81b37c93a1b270b20329d"
        "658675fc6ea534e0810a4432826bf58c941efb65d57a338bbd2e26640f89ffbc"
        "1a858efcb8550ee3a5e1998bd177e93a7363c344fe6b199ee5d02e82d522c4fe"
        "ba15452f80288a821a579116ec6dad2b3b310da903401aa62100ab5d1a36553e"
        "06203b33890cc9b832f79ef80560ccb9a39ce767967ed628c6ad573cb116dbef"
        "efd75499da96bd68a8a97b928a8bbc103b6621fcde2beca1231d206be6cd9ec7"
        "aff6f6c94fcd7204ed3455c68c83f4a41da4af2b74ef5c53f1d8ac70bdcb7ed1"
        "85ce81bd84359d44254d95629e9855a94a7c1958d1f8ada5d0532ed8a5aa3fb2"
        "d17ba70eb6248e594e1a2297acbbb39d502f1a8c6eb6f1ce22b3de1a1f40cc24"
        "554119a831a9aad6079cad88425de6bde1a9187ebb6092cf67bf2b13fd65f270"
        "88d78b7e883c8759d2c4f5c65adb7553878ad575f9fad878e80a0c9ba63bcbcc"
        "2732e69485bbc9c90bfbd62481d9089beccf80cfe2df16a2cf65bd92dd597b07"
        "07e0917af48bbb75fed413d238f5555a7a569d80c3414a8d0859dc65a46128ba"
        "b27af87a71314f318c782b23ebfe808b82b0ce26401d2e22f04d83d1255dc51a"
        "ddd3b75a2b1ae0784504df543af8969be3ea7082ff7fc9888c144da2af58429e"
        "c96031dbcad3dad9af0dcbaaaf268cb8fcffead94f3c7ca495e056a9b47acdb7"
        "51fb73e666c6c655ade8297297d07ad1ba5e43f1bca32301651339e22904cc8c"
        "42f58c30c04aafdb038dda0847dd988dcda6f3bfd15c4b4c4525004aa06eeff8"
        "ca61783aacec57fb3d1f92b0fe2fd1a85f6724517b65e614ad6808d6f6ee34df"
        "f7310fdc82aebfd904b01e1dc54b2927094b2db68d6f903b68401adebf5a7e08"
        "d78ff4ef5d63653a65040cf9bfd4aca7984a74d37145986780fc0b16ac451649"
        "de6188a7dbdf191f64b5fc5e2ab47b57f7f7276cd419c17a3ca8e1b939ae49e4"
        "88acba6b965610b5480109c8b17b80e1b7b750dfc7598d5d5011fd2dcc5600a3"
        "2ef5b52a1ecc820e308aa342721aac0943bf6686b64b2579376504ccc493d97e"
        "6aed3fb0f9cd71a43dd497f01f17c0e2cb3797aa2a2f256656168e6c496afc5f"
        "b93246f6b1116398a346f1a641f3b041e989f7914f90cc2c7fff357876e506b5"
        "0d334ba77c225bc307ba537152f3f1610e4eafe595f6d9d90d11faa933a15ef1"
        "369546868a7f3a45a96768d40fd9d03412c091c6315cf4fde7cb68606937380d"
        "b2eaaa707b4c4185c32eddcdd306705e4dc1ffc872eeee475a64dfac86aba41c"
        "0618983f8741c5ef68d3a101e8a3b8cac60c905c15fc910840b94c00a0b9d0",
        "0aab4c900501b3e24d7cdf4663326a3a87df5e4843b2cbdb67cbf6e460fec350"
        "aa5371b1508f9f4528ecea23c436d94b5e8fcd4f681e30a6ac00a9704a188a03",
        "1024",
    },
};

static int failures;

static void check(const char *name, bool passed)
{
    if (!passed) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static size_t from_hex(const char *hex, uint8_t *out, size_t capacity)
{
    size_t count = 0u;
    for (; hex[0] != '\0' && hex[1] != '\0' && count < capacity; hex += 2) {
        unsigned byte;
        if (sscanf(hex, "%2x", &byte) != 1) break;
        out[count++] = (uint8_t)byte;
    }
    return count;
}

static void check_sha512(const char *name, const uint8_t *bytes, size_t size, const char *expected)
{
    uint8_t digest[RECOMP_SHA512_BYTES], want[RECOMP_SHA512_BYTES];
    recomp_sha512(bytes, size, digest);
    check(name, from_hex(expected, want, sizeof want) == sizeof want && memcmp(digest, want, sizeof want) == 0);
}

int main(void)
{
    static uint8_t message[1024];
    uint8_t secret[32], key[32], signature[64], made[64], got[32];

    check_sha512("sha512 empty", NULL, 0u,
        "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
        "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e");
    check_sha512("sha512 abc", (const uint8_t *)"abc", 3u,
        "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    memset(message, 'a', 200u); /* past one 128-byte block, with the length in a second */
    check_sha512("sha512 200 a", message, 200u,
        "4b11459c33f52a22ee8236782714c150a3b2c60994e9acee17fe68947a3e6789"
        "f31e7668394592da7bef827cddca88c4e6f86e4df7ed1ae6cba71f3e98faee9f");

    for (size_t v = 0u; v < sizeof vectors / sizeof vectors[0]; ++v) {
        char name[64];
        from_hex(vectors[v].secret, secret, sizeof secret);
        from_hex(vectors[v].public_key, key, sizeof key);
        const size_t size = from_hex(vectors[v].message, message, sizeof message);
        from_hex(vectors[v].signature, signature, sizeof signature);
        recomp_ed25519_public_key(secret, got);
        snprintf(name, sizeof name, "TEST %s public key", vectors[v].name);
        check(name, memcmp(got, key, sizeof key) == 0);
        recomp_ed25519_sign(secret, message, size, made);
        snprintf(name, sizeof name, "TEST %s signature", vectors[v].name);
        check(name, memcmp(made, signature, sizeof signature) == 0);
        snprintf(name, sizeof name, "TEST %s verifies", vectors[v].name);
        check(name, recomp_ed25519_verify(key, message, size, signature));
    }

    /* TEST 3's key, message and signature, each changed in turn. */
    uint8_t forged[64], other[32];
    from_hex(vectors[2].public_key, key, sizeof key);
    const size_t size = from_hex(vectors[2].message, message, sizeof message);
    from_hex(vectors[2].signature, signature, sizeof signature);
    check("TEST 3 again", recomp_ed25519_verify(key, message, size, signature));
    message[0] ^= 1u;
    check("a changed message is refused", !recomp_ed25519_verify(key, message, size, signature));
    message[0] ^= 1u;
    check("a longer message is refused", !recomp_ed25519_verify(key, message, size + 1u, signature));
    memcpy(forged, signature, sizeof forged);
    forged[0] ^= 1u;
    check("a changed R is refused", !recomp_ed25519_verify(key, message, size, forged));
    memcpy(forged, signature, sizeof forged);
    forged[40] ^= 1u;
    check("a changed S is refused", !recomp_ed25519_verify(key, message, size, forged));
    memcpy(other, key, sizeof other);
    other[0] ^= 1u;
    check("a changed key is refused", !recomp_ed25519_verify(other, message, size, signature));
    from_hex(vectors[0].public_key, other, sizeof other);
    check("another key is refused", !recomp_ed25519_verify(other, message, size, signature));
    /* S + L: the same scalar mod L, refused only by S < L. */
    uint8_t order[32];
    from_hex("edd3f55c1a631258d69cf7a2def9de14000000000000000000000000000000" "10", order, sizeof order);
    memcpy(forged, signature, sizeof forged);
    unsigned carry = 0u;
    for (unsigned i = 0u; i < 32u; ++i) {
        carry += (unsigned)forged[32u + i] + order[i];
        forged[32u + i] = (uint8_t)carry;
        carry >>= 8;
    }
    check("S + L is refused", carry == 0u && !recomp_ed25519_verify(key, message, size, forged));
    /* y = p + 1, the same y as 1 written past p. */
    memset(other, 0xff, sizeof other);
    other[0] = 0xee;
    other[31] = 0x7f;
    check("a non-canonical key is refused", !recomp_ed25519_verify(other, message, size, signature));
    memset(other, 0, sizeof other);
    other[0] = 2u; /* no point has y = 2 */
    check("an off-curve key is refused", !recomp_ed25519_verify(other, message, size, signature));
    memset(other, 0, sizeof other);
    other[0] = 1u;
    other[31] = 0x80u; /* y = 1 has x = 0, which has no negative */
    check("x = 0 with its sign bit is refused", !recomp_ed25519_verify(other, message, size, signature));
    /* The identity point (0, 1) with R = (0, 1), S = 0 satisfies S*B = R + k*A,
       so only small-order key rejection stops a forgery under any message. */
    memset(other, 0, sizeof other);
    other[0] = 1u;
    memset(forged, 0, sizeof forged);
    forged[0] = 1u;
    check("the identity public key is refused", !recomp_ed25519_verify(other, message, size, forged));
    /* The order-2 point (0, -1) with R = (0, 1), S = 0 also satisfies the equation when k is even. */
    from_hex("ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f", other, sizeof other);
    check("an order-2 public key is refused", !recomp_ed25519_verify(other, message, size, forged));

    if (failures != 0) return 1;
    puts("PASS ed25519 matches RFC 8032 and refuses forgeries");
    return 0;
}
