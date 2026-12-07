# SPDX-License-Identifier: GPL-3.0-or-later
"""Ed25519 (RFC 8032, section 5.1) on the standard library alone, with an optional
cryptography fast path when installed.

The matchmaker signs its ED_NONCE answers with it and checks a player's ED_LOGON,
so a player's account is a public key: the store never holds anything that
logs on. Points are extended twisted Edwards coordinates (X, Y, Z, T), as the
RFC's section 6 reference has them. A signature's S must be below the group
order, every encoded point must be canonical, and small-order public keys are
refused on both paths. Not constant time in pure Python: the server only signs
with its own key, whose timing a remote player cannot measure through UDP jitter
at this rate.
"""
import hashlib

try:
    from cryptography.exceptions import InvalidSignature as _InvalidSignature
    from cryptography.hazmat.primitives.asymmetric import ed25519 as _fast
    from cryptography.hazmat.primitives.serialization import Encoding as _Encoding, PublicFormat as _PublicFormat
except ImportError:
    _fast = None

P = 2 ** 255 - 19
L = 2 ** 252 + 27742317777372353535851937790883648493  # the group order, "q" in RFC 8032's code
D = -121665 * pow(121666, P - 2, P) % P
SQRT_M1 = pow(2, (P - 1) // 4, P)
SEED_BYTES, KEY_BYTES, SIGNATURE_BYTES = 32, 32, 64

# The eight canonical small-order (torsion) points of Ed25519, where 8 * A == identity.
SMALL_ORDER = frozenset(bytes.fromhex(point) for point in (
    "0100000000000000000000000000000000000000000000000000000000000000",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
    "0000000000000000000000000000000000000000000000000000000000000080",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
    "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
    "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85",
    "0000000000000000000000000000000000000000000000000000000000000000",
    "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa",
))
# Non-canonical encodings of x = 0 (y = 1 or y = P - 1) with the sign bit set.
_ZERO_X_NEGATED = frozenset((
    (1 | (1 << 255)).to_bytes(32, "little"),
    ((P - 1) | (1 << 255)).to_bytes(32, "little"),
))


def _canonical_encoding(encoded):
    """True when y < P and x = 0 does not carry a sign bit (RFC 8032 section 5.1.3)."""
    y = int.from_bytes(encoded, "little") & ((1 << 255) - 1)
    return y < P and encoded not in _ZERO_X_NEGATED


def _add(a, b):
    """Point addition (RFC 8032 section 5.1.4), which also doubles."""
    x1, y1, z1, t1 = a
    x2, y2, z2, t2 = b
    e1, h1 = (y1 - x1) * (y2 - x2) % P, (y1 + x1) * (y2 + x2) % P
    c, dd = 2 * t1 * t2 * D % P, 2 * z1 * z2 % P
    e, f, g, h = h1 - e1, dd - c, dd + c, h1 + e1
    return e * f % P, g * h % P, f * g % P, e * h % P


def _multiply(scalar, point):
    result = (0, 1, 1, 0)
    while scalar:
        if scalar & 1:
            result = _add(result, point)
        point = _add(point, point)
        scalar >>= 1
    return result


def _is_small_order_point(point):
    """True when 8 * point is the identity, which holds only for the eight torsion points."""
    p = _add(point, point)
    p = _add(p, p)
    p = _add(p, p)
    return p[0] % P == 0 and (p[1] - p[2]) % P == 0


def _x_of(y, sign):
    """The x for y with that low bit, or None when no point has it (RFC 8032 section 5.1.3)."""
    if y >= P:
        return None  # a non-canonical encoding
    x2 = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P:
        x = x * SQRT_M1 % P
    if (x * x - x2) % P:
        return None
    return P - x if (x & 1) != sign else x


_BASE_Y = 4 * pow(5, P - 2, P) % P
_BASE_X = _x_of(_BASE_Y, 0)
BASE = (_BASE_X, _BASE_Y, 1, _BASE_X * _BASE_Y % P)


def _encode(point):
    inverse = pow(point[2], P - 2, P)
    x, y = point[0] * inverse % P, point[1] * inverse % P
    return (y | (x & 1) << 255).to_bytes(32, "little")


def _decode(encoded):
    y = int.from_bytes(encoded, "little")
    sign, y = y >> 255, y & ((1 << 255) - 1)
    x = _x_of(y, sign)
    return None if x is None else (x, y, 1, x * y % P)


def _hash_scalar(*parts):
    return int.from_bytes(hashlib.sha512(b"".join(parts)).digest(), "little") % L


def _expand(seed):
    if len(seed) != SEED_BYTES:
        raise ValueError("an Ed25519 seed is 32 bytes")
    digest = hashlib.sha512(seed).digest()
    scalar = int.from_bytes(digest[:32], "little")
    return (scalar & ((1 << 254) - 8)) | (1 << 254), digest[32:]


def is_small_order(public):
    """True when public is one of the eight canonical small-order points."""
    return len(public) == KEY_BYTES and public in SMALL_ORDER


def valid_public_key(public):
    """True when public is a canonical, on-curve, non-small-order 32-byte Ed25519 point."""
    return len(public) == KEY_BYTES and public not in SMALL_ORDER and _decode(public) is not None


def _public_key_pure(seed):
    return _encode(_multiply(_expand(seed)[0], BASE))


def _sign_pure(seed, message, public=None):
    scalar, prefix = _expand(seed)
    if public is None:
        public = _encode(_multiply(scalar, BASE))
    r = _hash_scalar(prefix, message)
    encoded_r = _encode(_multiply(r, BASE))
    s = (r + _hash_scalar(encoded_r, public, message) * scalar) % L
    return encoded_r + s.to_bytes(32, "little")


def _verify_pure(public, message, signature):
    if len(public) != KEY_BYTES or len(signature) != SIGNATURE_BYTES or public in SMALL_ORDER:
        return False
    point = _decode(public)
    r = _decode(signature[:32])
    s = int.from_bytes(signature[32:], "little")
    if point is None or r is None or s >= L or _is_small_order_point(point):
        return False
    k = _hash_scalar(signature[:32], public, message)
    left = _multiply(s, BASE)
    right = _add(r, _multiply(k, point))
    # x1/z1 == x2/z2 and y1/z1 == y2/z2, without an inversion
    return ((left[0] * right[2] - right[0] * left[2]) % P == 0 and
            (left[1] * right[2] - right[1] * left[2]) % P == 0)


def public_key(seed):
    """The 32-byte public key of a 32-byte seed (RFC 8032's private key)."""
    if len(seed) != SEED_BYTES:
        raise ValueError("an Ed25519 seed is 32 bytes")
    if _fast is not None:
        return _fast.Ed25519PrivateKey.from_private_bytes(seed).public_key().public_bytes(
            _Encoding.Raw, _PublicFormat.Raw)
    return _public_key_pure(seed)


def sign(seed, message, public=None):
    """The 64-byte signature of message; public, when the caller has it, saves one multiplication."""
    if len(seed) != SEED_BYTES:
        raise ValueError("an Ed25519 seed is 32 bytes")
    if _fast is not None:
        return _fast.Ed25519PrivateKey.from_private_bytes(seed).sign(message)
    return _sign_pure(seed, message, public)


def verify(public, message, signature):
    """True when signature is public's over message, and every part of it is canonical."""
    if len(public) != KEY_BYTES or len(signature) != SIGNATURE_BYTES or public in SMALL_ORDER:
        return False
    if _fast is not None:
        # OpenSSL accepts small-order keys and some non-canonical encodings unless checked first.
        if (not _canonical_encoding(public) or not _canonical_encoding(signature[:32]) or
                int.from_bytes(signature[32:], "little") >= L):
            return False
        try:
            _fast.Ed25519PublicKey.from_public_bytes(public).verify(signature, message)
            return True
        except (_InvalidSignature, ValueError):
            return False
    return _verify_pure(public, message, signature)
