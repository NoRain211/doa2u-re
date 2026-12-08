/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Ed25519 after TweetNaCl's (public domain): field elements are 16 signed
   limbs of 16 bits, points are extended coordinates, and every scalar
   multiplication is a constant-time ladder. TweetNaCl's shifts of negative
   numbers are written here as floor_shift, so nothing depends on how a
   compiler shifts a signed value. Verification adds what RFC 8032 requires
   and TweetNaCl skips: S < L and a canonical public key. */
#include "ed25519.h"

#include <string.h>

/* --- SHA-512 (FIPS 180-4) --- */

typedef struct Sha512 {
    uint64_t state[8];
    uint64_t length; /* bytes so far */
    uint8_t block[128];
    size_t used;
} Sha512;

static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

static uint64_t rotr64(uint64_t value, unsigned bits)
{
    return value >> bits | value << (64u - bits);
}

static void sha512_block(Sha512 *sha, const uint8_t *block)
{
    uint64_t w[80], v[8];
    for (unsigned i = 0u; i < 16u; ++i) {
        w[i] = 0u;
        for (unsigned j = 0u; j < 8u; ++j) w[i] = w[i] << 8 | block[8u * i + j];
    }
    for (unsigned i = 16u; i < 80u; ++i) {
        const uint64_t s0 = rotr64(w[i - 15u], 1u) ^ rotr64(w[i - 15u], 8u) ^ w[i - 15u] >> 7;
        const uint64_t s1 = rotr64(w[i - 2u], 19u) ^ rotr64(w[i - 2u], 61u) ^ w[i - 2u] >> 6;
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    memcpy(v, sha->state, sizeof v);
    for (unsigned i = 0u; i < 80u; ++i) {
        const uint64_t s1 = rotr64(v[4], 14u) ^ rotr64(v[4], 18u) ^ rotr64(v[4], 41u);
        const uint64_t choose = (v[4] & v[5]) ^ (~v[4] & v[6]);
        const uint64_t t1 = v[7] + s1 + choose + sha512_k[i] + w[i];
        const uint64_t s0 = rotr64(v[0], 28u) ^ rotr64(v[0], 34u) ^ rotr64(v[0], 39u);
        const uint64_t majority = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(v + 1, v, 7u * sizeof v[0]);
        v[4] += t1;
        v[0] = t1 + s0 + majority;
    }
    for (unsigned i = 0u; i < 8u; ++i) sha->state[i] += v[i];
}

static void sha512_init(Sha512 *sha)
{
    static const uint64_t initial[8] = {
        0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
        0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull,
    };
    memcpy(sha->state, initial, sizeof initial);
    sha->length = 0u;
    sha->used = 0u;
}

static void sha512_update(Sha512 *sha, const uint8_t *bytes, size_t size)
{
    sha->length += size;
    while (size != 0u) {
        size_t take = sizeof sha->block - sha->used;
        if (take > size) take = size;
        memcpy(sha->block + sha->used, bytes, take);
        sha->used += take;
        bytes += take;
        size -= take;
        if (sha->used == sizeof sha->block) {
            sha512_block(sha, sha->block);
            sha->used = 0u;
        }
    }
}

static void sha512_final(Sha512 *sha, uint8_t digest[RECOMP_SHA512_BYTES])
{
    const uint64_t bits = sha->length << 3; /* a message under 2^61 bytes: the length's high half is 0 */
    sha->block[sha->used++] = 0x80u;
    if (sha->used > sizeof sha->block - 16u) {
        memset(sha->block + sha->used, 0, sizeof sha->block - sha->used);
        sha512_block(sha, sha->block);
        sha->used = 0u;
    }
    memset(sha->block + sha->used, 0, sizeof sha->block - sha->used);
    for (unsigned i = 0u; i < 8u; ++i) sha->block[120u + i] = (uint8_t)(bits >> (56u - 8u * i));
    sha512_block(sha, sha->block);
    for (unsigned i = 0u; i < 64u; ++i) digest[i] = (uint8_t)(sha->state[i / 8u] >> (56u - 8u * (i % 8u)));
}

void recomp_sha512(const uint8_t *bytes, size_t size, uint8_t digest[RECOMP_SHA512_BYTES])
{
    Sha512 sha;
    sha512_init(&sha);
    sha512_update(&sha, bytes, size);
    sha512_final(&sha, digest);
}

/* --- GF(2^255 - 19) --- */

typedef int64_t gf[16];

static const gf gf0 = {0};
static const gf gf1 = {1};
/* d = -121665/121666, 2d, the base point's x and y, and sqrt(-1), from tools/ed25519.py. */
static const gf curve_d = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
static const gf curve_d2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
static const gf base_x = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
static const gf base_y = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
static const gf sqrt_m1 = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
/* The group order L, little endian. */
static const uint8_t order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2,
    0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x10};

/* floor(value / 2^bits) for |value| < 2^62, as an arithmetic shift would give,
   through unsigned arithmetic only: 2^62 is a multiple of 2^bits. */
static int64_t floor_shift(int64_t value, unsigned bits)
{
    return (int64_t)(((uint64_t)value + ((uint64_t)1 << 62)) >> bits) - ((int64_t)1 << (62u - bits));
}

static void set25519(gf out, const gf in)
{
    memcpy(out, in, sizeof(gf));
}

static void car25519(gf o)
{
    for (unsigned i = 0u; i < 16u; ++i) {
        const int64_t carry = floor_shift(o[i], 16u);
        o[i] -= carry * 65536;
        if (i < 15u) o[i + 1u] += carry;
        else o[0] += 38 * carry; /* 2^256 = 38 mod p */
    }
}

/* Swaps p and q when bit is 1, in constant time. */
static void sel25519(gf p, gf q, int64_t bit)
{
    const int64_t mask = -bit;
    for (unsigned i = 0u; i < 16u; ++i) {
        const int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t out[32], const gf n)
{
    gf m, t;
    set25519(t, n);
    car25519(t);
    car25519(t);
    car25519(t);
    for (unsigned pass = 0u; pass < 2u; ++pass) {
        m[0] = t[0] - 0xffed;
        for (unsigned i = 1u; i < 15u; ++i) {
            m[i] = t[i] - 0xffff - (floor_shift(m[i - 1u], 16u) & 1);
            m[i - 1u] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - (floor_shift(m[14], 16u) & 1);
        const int64_t borrow = floor_shift(m[15], 16u) & 1;
        m[14] &= 0xffff;
        sel25519(t, m, 1 - borrow);
    }
    for (unsigned i = 0u; i < 16u; ++i) {
        out[2u * i] = (uint8_t)(t[i] & 0xff);
        out[2u * i + 1u] = (uint8_t)((t[i] >> 8) & 0xff);
    }
}

/* 0 when the 32 bytes match, else 1, in constant time. */
static int differ32(const uint8_t *a, const uint8_t *b)
{
    unsigned diff = 0u;
    for (unsigned i = 0u; i < 32u; ++i) diff |= (unsigned)(a[i] ^ b[i]);
    return (int)(((diff - 1u) >> 8) & 1u) ^ 1; /* diff - 1 wraps only when diff is 0 */
}

static int neq25519(const gf a, const gf b)
{
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return differ32(c, d);
}

static uint8_t par25519(const gf a)
{
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1u;
}

static void unpack25519(gf out, const uint8_t in[32])
{
    for (unsigned i = 0u; i < 16u; ++i) out[i] = in[2u * i] + ((int64_t)in[2u * i + 1u] << 8);
    out[15] &= 0x7fff;
}

static void add25519(gf o, const gf a, const gf b)
{
    for (unsigned i = 0u; i < 16u; ++i) o[i] = a[i] + b[i];
}

static void sub25519(gf o, const gf a, const gf b)
{
    for (unsigned i = 0u; i < 16u; ++i) o[i] = a[i] - b[i];
}

static void mul25519(gf o, const gf a, const gf b)
{
    int64_t t[31] = {0};
    for (unsigned i = 0u; i < 16u; ++i)
        for (unsigned j = 0u; j < 16u; ++j) t[i + j] += a[i] * b[j];
    for (unsigned i = 0u; i < 15u; ++i) t[i] += 38 * t[i + 16u];
    for (unsigned i = 0u; i < 16u; ++i) o[i] = t[i];
    car25519(o);
    car25519(o);
}

static void sqr25519(gf o, const gf a)
{
    mul25519(o, a, a);
}

/* a^(p-2) */
static void inv25519(gf out, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 253; a >= 0; --a) {
        sqr25519(c, c);
        if (a != 2 && a != 4) mul25519(c, c, in);
    }
    set25519(out, c);
}

/* a^((p-5)/8) */
static void pow2523(gf out, const gf in)
{
    gf c;
    set25519(c, in);
    for (int a = 250; a >= 0; --a) {
        sqr25519(c, c);
        if (a != 1) mul25519(c, c, in);
    }
    set25519(out, c);
}

/* --- the curve: points are (X, Y, Z, T) with x = X/Z, y = Y/Z, xy = T/Z --- */

static void point_add(gf p[4], gf q[4])
{
    gf a, b, c, d, t, e, f, g, h;
    sub25519(a, p[1], p[0]);
    sub25519(t, q[1], q[0]);
    mul25519(a, a, t);
    add25519(b, p[0], p[1]);
    add25519(t, q[0], q[1]);
    mul25519(b, b, t);
    mul25519(c, p[3], q[3]);
    mul25519(c, c, curve_d2);
    mul25519(d, p[2], q[2]);
    add25519(d, d, d);
    sub25519(e, b, a);
    sub25519(f, d, c);
    add25519(g, d, c);
    add25519(h, b, a);
    mul25519(p[0], e, f);
    mul25519(p[1], h, g);
    mul25519(p[2], g, f);
    mul25519(p[3], e, h);
}

static void point_swap(gf p[4], gf q[4], uint8_t bit)
{
    for (unsigned i = 0u; i < 4u; ++i) sel25519(p[i], q[i], bit);
}

static void point_pack(uint8_t out[32], gf p[4])
{
    gf tx, ty, zi;
    inv25519(zi, p[2]);
    mul25519(tx, p[0], zi);
    mul25519(ty, p[1], zi);
    pack25519(out, ty);
    out[31] ^= (uint8_t)(par25519(tx) << 7);
}

/* p = s * q, which uses up q. */
static void scalar_mult(gf p[4], gf q[4], const uint8_t s[32])
{
    set25519(p[0], gf0);
    set25519(p[1], gf1);
    set25519(p[2], gf1);
    set25519(p[3], gf0);
    for (int i = 255; i >= 0; --i) {
        const uint8_t bit = (uint8_t)((s[i / 8] >> (i & 7)) & 1);
        point_swap(p, q, bit);
        point_add(q, p);
        point_add(p, p);
        point_swap(p, q, bit);
    }
}

static void scalar_base(gf p[4], const uint8_t s[32])
{
    gf q[4];
    set25519(q[0], base_x);
    set25519(q[1], base_y);
    set25519(q[2], gf1);
    mul25519(q[3], base_x, base_y);
    scalar_mult(p, q, s);
}

/* -A from A's encoding; false for an encoding RFC 8032 section 5.1.3 rejects:
   y not below p, no x for y, or x = 0 with the sign bit set. */
static bool unpack_negative(gf r[4], const uint8_t p[32])
{
    gf t, chk, num, den, den2, den4, den6;
    /* y >= p = 2^255 - 19: the top byte 0x7f, then 0xff down to byte 1, and byte 0 at least 0xed. */
    bool high = (p[31] & 0x7fu) == 0x7fu && p[0] >= 0xedu;
    for (unsigned i = 1u; i < 31u; ++i) high = high && p[i] == 0xffu;
    if (high) return false;
    set25519(r[2], gf1);
    unpack25519(r[1], p);
    sqr25519(num, r[1]);
    mul25519(den, num, curve_d);
    sub25519(num, num, r[2]);
    add25519(den, r[2], den);
    sqr25519(den2, den);
    sqr25519(den4, den2);
    mul25519(den6, den4, den2);
    mul25519(t, den6, num);
    mul25519(t, t, den);
    pow2523(t, t);
    mul25519(t, t, num);
    mul25519(t, t, den);
    mul25519(t, t, den);
    mul25519(r[0], t, den);
    sqr25519(chk, r[0]);
    mul25519(chk, chk, den);
    if (neq25519(chk, num)) mul25519(r[0], r[0], sqrt_m1);
    sqr25519(chk, r[0]);
    mul25519(chk, chk, den);
    if (neq25519(chk, num)) return false;
    if ((p[31] >> 7) != 0u && !neq25519(r[0], gf0)) return false;
    if (par25519(r[0]) == (p[31] >> 7)) sub25519(r[0], gf0, r[0]);
    mul25519(r[3], r[0], r[1]);
    return true;
}

/* --- scalars mod L --- */

static void mod_order(uint8_t r[32], int64_t x[64])
{
    int64_t carry;
    for (int i = 63; i >= 32; --i) {
        int j;
        carry = 0;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * order[j - (i - 32)];
            carry = floor_shift(x[j] + 128, 8u);
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - floor_shift(x[31], 4u) * order[j];
        carry = floor_shift(x[j], 8u);
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j) x[j] -= carry * order[j];
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += floor_shift(x[i], 8u);
        r[i] = (uint8_t)(x[i] & 255);
    }
}

/* A 64-byte digest mod L, into its first 32 bytes. */
static void reduce(uint8_t r[64])
{
    int64_t x[64];
    for (unsigned i = 0u; i < 64u; ++i) x[i] = r[i];
    memset(r, 0, 64u);
    mod_order(r, x);
}

/* S < L, compared from the top byte down. */
static bool below_order(const uint8_t s[32])
{
    for (int i = 31; i >= 0; --i) {
        if (s[i] < order[i]) return true;
        if (s[i] > order[i]) return false;
    }
    return false;
}

/* 8 * point == identity (0, Z, Z, 0), which holds only for the eight torsion points. */
static bool is_small_order(const gf point[4])
{
    gf t[4];
    for (unsigned i = 0u; i < 4u; ++i) set25519(t[i], point[i]);
    point_add(t, t);
    point_add(t, t);
    point_add(t, t);
    return !neq25519(t[0], gf0) && !neq25519(t[1], t[2]);
}

/* Clears key material on the stack without the compiler eliding the stores. */
static void wipe(void *bytes, size_t size)
{
    volatile uint8_t *at = (volatile uint8_t *)bytes;
    for (size_t i = 0u; i < size; ++i) at[i] = 0u;
}

/* --- Ed25519 --- */

static void expand(const uint8_t seed[RECOMP_ED25519_SEED_BYTES], uint8_t d[64])
{
    recomp_sha512(seed, RECOMP_ED25519_SEED_BYTES, d);
    d[0] &= 248u;
    d[31] &= 127u;
    d[31] |= 64u;
}

void recomp_ed25519_public_key(const uint8_t seed[RECOMP_ED25519_SEED_BYTES], uint8_t key[RECOMP_ED25519_KEY_BYTES])
{
    uint8_t d[64];
    gf p[4];
    expand(seed, d);
    scalar_base(p, d);
    point_pack(key, p);
    wipe(d, sizeof d);
}

void recomp_ed25519_sign(const uint8_t seed[RECOMP_ED25519_SEED_BYTES], const uint8_t *message, size_t size,
    uint8_t signature[RECOMP_ED25519_SIGNATURE_BYTES])
{
    uint8_t d[64], key[32], r[64], h[64];
    int64_t x[64];
    gf p[4];
    Sha512 sha;
    expand(seed, d);
    scalar_base(p, d);
    point_pack(key, p);
    sha512_init(&sha);
    sha512_update(&sha, d + 32, 32u);
    sha512_update(&sha, message, size);
    sha512_final(&sha, r);
    reduce(r);
    scalar_base(p, r);
    point_pack(signature, p);
    sha512_init(&sha);
    sha512_update(&sha, signature, 32u);
    sha512_update(&sha, key, 32u);
    sha512_update(&sha, message, size);
    sha512_final(&sha, h);
    reduce(h);
    memset(x, 0, sizeof x);
    for (unsigned i = 0u; i < 32u; ++i) x[i] = r[i];
    for (unsigned i = 0u; i < 32u; ++i)
        for (unsigned j = 0u; j < 32u; ++j) x[i + j] += (int64_t)h[i] * d[j];
    mod_order(signature + 32, x);
    wipe(d, sizeof d);
    wipe(r, sizeof r);
    wipe(x, sizeof x);
    wipe(&sha, sizeof sha);
}

bool recomp_ed25519_verify(const uint8_t key[RECOMP_ED25519_KEY_BYTES], const uint8_t *message, size_t size,
    const uint8_t signature[RECOMP_ED25519_SIGNATURE_BYTES])
{
    uint8_t h[64], check[32];
    gf p[4], q[4];
    Sha512 sha;
    if (!below_order(signature + 32) || !unpack_negative(q, key) || is_small_order(q)) return false;
    sha512_init(&sha);
    sha512_update(&sha, signature, 32u);
    sha512_update(&sha, key, 32u);
    sha512_update(&sha, message, size);
    sha512_final(&sha, h);
    reduce(h);
    scalar_mult(p, q, h);    /* -kA */
    scalar_base(q, signature + 32); /* SB */
    point_add(p, q);
    point_pack(check, p);
    /* The encoding of SB - kA is canonical, so a non-canonical R never matches it. */
    return differ32(check, signature) == 0;
}
