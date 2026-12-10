# SPDX-License-Identifier: GPL-3.0-or-later
import ast
import asyncio
import contextlib
import hashlib
import io
import json
import os
import stat
import re
import socket
import struct
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

# `python -m unittest tools/test_matchmaker.py` runs from the repository root,
# where the matchmaker module is not on the path; `discover -s tools` already
# has it there.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import ed25519
import matchmaker as mm

A_AT = ("203.0.113.7", 47701)
B_AT = ("198.51.100.9", 51234)
C_AT = ("192.0.2.44", 40000)
A6_AT = ("2001:db8::7", 47701)
B6_AT = ("2001:db8:1::9", 51234)
BUILD = b"a" * mm.DIGEST
OTHER_BUILD = b"b" * mm.DIGEST
NO_TOKENS = bytes(2 * mm.TOKEN)  # LiveTest.send fills in the sender's nonce and cookie


def proof_for(secret):
    """The 32-byte proof a client makes from a 32-byte secret."""
    return hashlib.sha256(b"doa2u-live" + secret).digest()


def xuid_for(proof):
    """The XUID the server accepts with this proof."""
    return mm.xuid_of(proof)


PROOF = proof_for(bytes(32))
OTHER_PROOF = proof_for(bytes((1,)) * 32)
THIRD_PROOF = proof_for(bytes((2,)) * 32)
A, B, C = xuid_for(PROOF), xuid_for(OTHER_PROOF), xuid_for(THIRD_PROOF)
PROOFS = {A: PROOF, B: OTHER_PROOF, C: THIRD_PROOF}


def ed_seed_for(secret):
    """The Ed25519 seed a client makes from a 32-byte secret (live_identity.c)."""
    return hashlib.sha256(b"doa2u-live-ed25519" + secret).digest()


# The Ed25519 accounts of the same secrets: other XUIDs, those of their public keys.
ED_SEED, ED_OTHER_SEED = ed_seed_for(bytes(32)), ed_seed_for(bytes((1,)) * 32)
ED_PUBLIC, ED_OTHER_PUBLIC = ed25519.public_key(ED_SEED), ed25519.public_key(ED_OTHER_SEED)
ED_A, ED_B = mm.xuid_of_ed(ED_PUBLIC), mm.xuid_of_ed(ED_OTHER_PUBLIC)
SERVER_SEED = hashlib.sha256(b"matchmaker test server").digest()
NO_KID = bytes(8)
# DOA2U's title id, from its XBE certificate (VA 0x10184 + 8), as LIVE_TITLE in
# recomp-runtime/live_client.c.
TITLE = 0x54430006


def nonce(sender):
    """A stand-in for the random nonce of the client socket at sender."""
    key = mm.endpoint(sender)
    return key + b"\0\0" if len(key) == 6 else hashlib.sha256(key).digest()[:mm.TOKEN]


def live(kind, body):
    return mm.header(kind) + NO_TOKENS + body


def guest(ina=0x0a0100ff, port=1000, payload=b"pads", magic=mm.DATAGRAM_MAGIC, version=1):
    """One guest datagram as live_transport.c wraps it."""
    return magic + bytes((version,)) + struct.pack(">I", ina) + struct.pack(">H", port) + payload


def live_relaying(destination, **fields):
    """A LIVE_RELAY to destination's virtual address, carrying one guest datagram."""
    return live(mm.LIVE_RELAY, struct.pack(">I", destination) + guest(**fields))


def challenge_body(req=1, xuid=A):
    return mm.CHALLENGE_BODY.pack(req, xuid)


def ed_challenge_body(req=1, xuid=ED_A, legacy=0):
    return mm.ED_CHALLENGE_BODY.pack(req, xuid, legacy)


def logon_body(req=1, xuid=A, proof=None, digest=BUILD, title=TITLE, state=0, kid=NO_KID, tag=b"KASUMI",
               nonce=None):
    """A LOGON as a client with this proof sends it: the proof itself for a new XUID (no nonce),
    else its answer to the server's nonce."""
    if proof is None:
        proof = PROOFS[xuid]
    body = mm.LOGON_BODY.pack(req, xuid, proof, digest, title, state, kid, len(tag), tag.ljust(15, b"\0"))
    if nonce is None:
        return body
    answer = mm.logon_answer(hashlib.sha256(proof).digest(), nonce, body)
    return body[:mm.LOGON_ANSWER.start] + answer + body[mm.LOGON_ANSWER.stop:]


def ed_logon_body(req=1, seed=ED_SEED, nonce=bytes(16), xuid=None, public=None, digest=BUILD, title=TITLE,
                  state=0, kid=NO_KID, tag=b"KASUMI"):
    """An ED_LOGON as a client with this seed signs it over the server's nonce."""
    signer = ed25519.public_key(seed)
    public = signer if public is None else public
    xuid = mm.xuid_of_ed(public) if xuid is None else xuid
    body = mm.ED_LOGON_BODY.pack(req, xuid, public, bytes(64), digest, title, state, kid, len(tag), tag.ljust(15, b"\0"))
    signature = ed25519.sign(seed, mm.ed_logon_signed(nonce, body), signer)
    return body[:mm.ED_LOGON_SIGNATURE.start] + signature + body[mm.ED_LOGON_SIGNATURE.stop:]


def ed_upgrade_body(req=1, xuid=A, proof=PROOF, seed=ED_SEED, nonce=bytes(16), server_public=None, public=None,
                    digest=BUILD, title=TITLE, state=0, kid=NO_KID, tag=b"KASUMI"):
    """An ED_UPGRADE converting an existing HMAC account in place to Ed25519."""
    signer = ed25519.public_key(seed)
    public = signer if public is None else public
    if server_public is None:
        server_public = ed25519.public_key(SERVER_SEED)
    body = mm.ED_UPGRADE_BODY.pack(req, xuid, public, bytes(64), bytes(32), digest, title, state, kid,
                                   len(tag), tag.ljust(15, b"\0"))
    mac = mm.ed_upgrade_hmac(hashlib.sha256(proof).digest(), nonce, server_public, body)
    body = body[:mm.ED_UPGRADE_HMAC.start] + mac + body[mm.ED_UPGRADE_HMAC.stop:]
    signature = ed25519.sign(seed, mm.ed_upgrade_signed(nonce, server_public, body), signer)
    return body[:mm.ED_UPGRADE_SIGNATURE.start] + signature + body[mm.ED_UPGRADE_SIGNATURE.stop:]


def put_body(req=2, kid=NO_KID, slots=(1, 7, 0, 0), attrs=b"\x01\x02"):
    return mm.SESSION_PUT_BODY.pack(req, kid, *slots, len(attrs)) + attrs


def search_body(req=3, procedure=0, filters=b""):
    return mm.SEARCH_BODY.pack(req, procedure, len(filters)) + filters


def search_filters(*slots):
    """The seven records OptiMatch packs, one per search slot; None is the wildcard
    the game writes for a dialog's "any", a number the value it sends otherwise."""
    assert len(slots) == mm.SEARCH_FILTER_COUNT
    return b"".join(struct.pack("<4I", mm.SEARCH_ANY_ID, 0, 0, 0) if value is None
                    else struct.pack("<4I", 0, 0, value, 0) for value in slots)


def attributes(mode=3, first=0, second=0, ranks=(0, 19), voice=0, language=0):
    """The 27-attribute blob a host packs from g_session_attributes (0xf24918), zeros elsewhere.
    ranks is (lowest, highest) in the game's rank points, as the create page stores
    them; the offsets are the guest's little-endian integers (0x7bfd00's spec)."""
    blob = bytearray(0x292)
    struct.pack_into("<Q", blob, 0x00, mode)
    struct.pack_into("<Q", blob, 0x08, first)
    struct.pack_into("<Q", blob, 0x10, second)
    struct.pack_into("<Q", blob, 0x152, ranks[1])
    struct.pack_into("<Q", blob, 0x15A, ranks[0])
    struct.pack_into("<Q", blob, 0x162, voice)
    struct.pack_into("<Q", blob, 0x16A, language)
    return bytes(blob)


def find_body(req=4, kid=NO_KID):
    return mm.FIND_BODY.pack(req, kid)


def connect_body(req=5, ina=0):
    return mm.CONNECT_BODY.pack(req, ina)


def friends_body(req=6):
    return mm.FRIENDS_BODY.pack(req)


def friend_op_body(req=7, op=1, xuid=B, answer=0, kid=NO_KID):
    return mm.FRIEND_OP_BODY.pack(req, op, xuid, answer, kid)


def mutes_body(req=8):
    return mm.MUTES_BODY.pack(req)


def feedback_body(req=9, xuid=B, kind=1):
    return mm.FEEDBACK_BODY.pack(req, xuid, kind)


def write_body(req=10, board=1, xuid=A, stats=((1, 1, 100),)):
    return (mm.STAT_WRITE_BODY.pack(req, board, xuid, len(stats)) +
            b"".join(mm.STAT_ITEM.pack(*stat) for stat in stats))


def group_7_stats():
    """The 61 entries a group-7 write carries: ids 0..59 and the score -2."""
    return [(stat_id, 2, 0x100000000 + stat_id) for stat_id in range(60)] + [(0xFFFE, 2, 1234567890123)]


def read_body(req=11, board=1, xuids=(A,)):
    return mm.STAT_READ_BODY.pack(req, board, len(xuids)) + b"".join(struct.pack(">Q", xuid) for xuid in xuids)


def leaders_body(req=12, board=1, pivot=0, first=1, count=10):
    return mm.LEADERS_BODY.pack(req, board, pivot, first, count)


class LiveTest(unittest.TestCase):
    """The Live kinds: accounts, sessions, friends and stats."""

    def setUp(self):
        self.serial = 0
        self.request = 0
        self.server = mm.Matchmaker(random_bytes=self.random)

    def random(self, count):
        """A deterministic stand-in for os.urandom, so kids and keys can be checked."""
        self.serial += 1
        return bytes((self.serial * 37 + i) & 0xff for i in range(count))

    def next_request(self):
        """A fresh request id, as the client gives each request."""
        self.request += 1
        return self.request

    def send(self, data, sender, now, cookie=None):
        """Sends a Live packet with its nonce and, unless one is given, the server's cookie."""
        if cookie is None:
            cookie = self.server.cookie(sender, int(now // mm.COOKIE_SECONDS))
        data = data[:6] + nonce(sender) + cookie + data[mm.ASKED:]
        answers = self.server.handle(data, sender, now)
        for packet, to in answers:
            self.assertLessEqual(len(packet), mm.MAX_PACKET)
            self.assertEqual(packet[6:6 + mm.TOKEN], nonce(to))
        return answers

    def one(self, data, sender, now, kind, cookie=None):
        """The single answer of a kind, from sender, after its header and nonce."""
        answers = self.send(data, sender, now, cookie)
        self.assertEqual(len(answers), 1)
        packet, to = answers[0]
        self.assertEqual((to, packet[5]), (sender, kind))
        return packet[mm.ASKED - mm.TOKEN:]

    def challenge(self, sender=A_AT, xuid=A, now=0.0, req=None):
        """Asks for a LOGON's nonce: the request id, whether the XUID has an account, and the nonce."""
        req = self.next_request() if req is None else req
        return mm.NONCE_BODY.unpack(self.one(live(mm.CHALLENGE, challenge_body(req, xuid)), sender, now, mm.NONCE))

    def logon(self, sender=A_AT, xuid=A, proof=None, tag=b"KASUMI", now=0.0, state=0, kid=NO_KID,
              digest=BUILD, title=TITLE, req=None):
        """A whole logon, as the client does it: CHALLENGE, then the LOGON that answers its nonce."""
        req, known, nonce = self.challenge(sender, xuid, now, req)
        body = self.one(live(mm.LOGON, logon_body(req, xuid, proof, digest, title, state, kid, tag,
                                                  nonce if known else None)), sender, now, mm.LOGGED)
        return mm.LOGGED_BODY.unpack(body)

    def ed_challenge(self, sender=A_AT, xuid=ED_A, now=0.0, req=None, legacy=0):
        """Asks for an ED_LOGON's nonce: request, status, target XUID, nonce, server key and signature."""
        req = self.next_request() if req is None else req
        return mm.ED_NONCE_BODY.unpack(self.one(live(mm.ED_CHALLENGE, ed_challenge_body(req, xuid, legacy)),
                                                sender, now, mm.ED_NONCE))

    def ed_logon(self, sender=A_AT, seed=ED_SEED, now=0.0, tag=b"KASUMI", state=0, kid=NO_KID, req=None, legacy=0):
        """A whole Ed25519 logon: ED_CHALLENGE, then the ED_LOGON signed over its nonce."""
        xuid = mm.xuid_of_ed(ed25519.public_key(seed))
        req, _, target, nonce, _, _ = self.ed_challenge(sender, xuid, now, req, legacy=legacy)
        body = self.one(live(mm.ED_LOGON, ed_logon_body(req, seed, nonce, xuid=target, state=state, kid=kid,
                                                        tag=tag)), sender, now, mm.LOGGED)
        return mm.LOGGED_BODY.unpack(body)

    def heartbeat(self, sender=A_AT, xuid=ED_A, now=0.0, state=0, kid=NO_KID, req=None):
        req = self.next_request() if req is None else req
        return mm.LOGGED_BODY.unpack(self.one(live(mm.HEARTBEAT, mm.HEARTBEAT_BODY.pack(req, xuid, state, kid)),
                                              sender, now, mm.LOGGED))

    def put(self, sender=A_AT, now=0.0, req=None, kid=NO_KID, slots=(1, 7, 0, 0), attrs=b"\x01\x02"):
        body = self.one(live(mm.SESSION_PUT, put_body(self.next_request() if req is None else req, kid, slots, attrs)),
                        sender, now, mm.SESSION_OK)
        return mm.SESSION_OK_BODY.unpack(body)

    def search(self, sender=A_AT, now=0.0, req=None, procedure=0, filters=b""):
        req = self.next_request() if req is None else req
        return [self.row(packet[mm.ASKED - mm.TOKEN:]) for packet, _ in
                self.send(live(mm.SEARCH, search_body(req, procedure, filters)), sender, now)]

    def row(self, body):
        """The request, hresult, index, total and the fields of one RESULT body."""
        req, hresult, index, total = mm.RESULT_BODY.unpack_from(body)
        if total == 0:
            return req, hresult, index, total, None
        return req, hresult, index, total, mm.RESULT_ROW.unpack_from(body, mm.RESULT_BODY.size)

    def friends(self, sender=A_AT, now=0.0, req=None):
        req = self.next_request() if req is None else req
        return [mm.FRIEND_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)
                for packet, _ in self.send(live(mm.FRIENDS, friends_body(req)), sender, now)]

    def done(self, body):
        return mm.DONE_BODY.unpack_from(body)

    def outcome(self, data, sender, now):
        """The hresult of a request's DONE, which comes before an answer's PUSH."""
        answers = self.send(data, sender, now)
        self.assertEqual(answers[0][0][5], mm.DONE)
        return mm.DONE_BODY.unpack_from(answers[0][0], mm.ASKED - mm.TOKEN)[1]

    def stats(self, sender=A_AT, now=0.0, req=None, board=1, xuids=(A,)):
        req = self.next_request() if req is None else req
        return [mm.STATROW_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN) + (packet,) for packet, _ in
                self.send(live(mm.STAT_READ, read_body(req, board, xuids)), sender, now)]

    def leaders(self, sender=A_AT, now=0.0, req=None, board=1, pivot=0, first=1, count=10):
        req = self.next_request() if req is None else req
        return [mm.STATROW_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN) for packet, _ in
                self.send(live(mm.LEADERS, leaders_body(req, board, pivot, first, count)), sender, now)]

    def online(self, now=0.0):
        self.logon(A_AT, A, tag=b"KASUMI", now=now)
        self.logon(B_AT, B, tag=b"AYANE", now=now)
        self.logon(C_AT, C, tag=b"HAYATE", now=now)

    def fill_accounts(self, count=mm.MAX_ACCOUNTS):
        """Fills the account table without logging on, as a long-running server would hold it."""
        for index in range(count):
            account = mm.Account(1 << 60 | index, hashlib.sha256(b"fill%d" % index).digest(),
                                 b"F%d" % index, TITLE)
            account.ina = self.server.next_ina()
            account.seen = 10.0
            self.server.add_account(account)

    def test_logon_registers_an_account_and_gives_a_virtual_address(self):
        req, hresult, ina, length, tag = self.logon()
        self.assertEqual((req, hresult, length, tag[:length]), (1, 0, 6, b"KASUMI"))
        self.assertEqual(ina, 0x0a010001)  # 10.1.0.1, never loopback and never 10.0.*
        self.assertEqual(self.logon(now=5.0, tag=b"OTHER")[2], ina)  # a heartbeat keeps the address
        self.assertEqual(self.logon(now=5.0, tag=b"OTHER")[4][:6], b"KASUMI")  # and the gamertag
        self.assertEqual(self.logon(B_AT, B, tag=b"AYANE", now=5.0)[2], 0x0a010002)

    def test_another_proof_is_refused_and_a_taken_gamertag_gets_a_digit(self):
        self.logon()
        # A new account asking for a taken gamertag gets a digit; the first keeps its own.
        self.assertEqual(self.logon(B_AT, B, proof=OTHER_PROOF, tag=b"KASUMI")[4][:7], b"KASUMI1")
        self.assertEqual(self.logon(A_AT, A, proof=OTHER_PROOF, now=1.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.logon(C_AT, C, tag=b"KASUMI", now=1.0)[4][:7], b"KASUMI2")
        self.assertEqual(self.logon(A_AT, A, now=2.0)[4][:6], b"KASUMI")  # its own proof still logs on

    def test_a_banned_or_default_name_logs_on_as_player_until_the_player_has_a_name(self):
        self.assertEqual(self.logon(tag=b"N4ZI")[4][:6], b"PLAYER")
        self.assertEqual(self.logon(B_AT, B, tag=b"", now=1.0)[4][:7], b"PLAYER1")
        self.assertEqual(self.logon(B_AT, B, tag=b"", now=2.0)[4][:7], b"PLAYER1")  # no churn
        self.assertEqual(self.logon(tag=b"AYANE", now=3.0)[4][:5], b"AYANE")  # a fallback takes a real name
        self.assertEqual(self.logon(tag=b"KASUMI", now=4.0)[4][:5], b"AYANE")  # which then stays

    def test_a_digit_suffix_never_makes_a_banned_gamertag(self):
        self.fill_accounts(8)
        for index, tag in enumerate((b"148", b"1481", b"1482", b"1483", b"1484", b"1485", b"1486", b"1487")):
            self.server.set_gamertag(self.server.accounts[1 << 60 | index], tag)
        self.assertEqual(self.logon(tag=b"148")[4][:4], b"1489")  # not 1488

    def test_a_logon_must_carry_the_xuid_of_its_proof(self):
        self.logon()
        # A client cannot squat another player's XUID, which search results show.
        self.assertEqual(self.logon(A_AT, A, proof=OTHER_PROOF, now=1.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.logon(B_AT, B, proof=PROOF, now=1.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.server.accounts[A].key, hashlib.sha256(PROOF).digest())
        self.assertEqual(self.logon(B_AT, B, now=1.0)[1], 0)

    def test_a_logon_without_a_challenge_is_refused(self):
        # What a client from before the challenge sends: its proof, unasked. It registers nothing.
        body = self.one(live(mm.LOGON, logon_body(900)), A_AT, 0.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(body)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.server.accounts, {})
        self.assertEqual(self.logon(now=1.0)[1], 0)
        # Nor does the proof log an account on once it has a challenge: only the answer does.
        req, known, nonce = self.challenge(now=2.0)
        self.assertEqual(known, 1)
        body = self.one(live(mm.LOGON, logon_body(req)), A_AT, 2.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(body)[1], mm.E_ACCESSDENIED)

    def test_a_resent_logon_needs_no_room_in_the_cache(self):
        self.logon()
        full = {("x", i): ([], 1e9) for i in range(mm.MAX_CACHE)}
        self.server.live_cache, self.server.cache_keys = dict(full), {}
        req, known, nonce = self.challenge(now=5.0)
        logon = live(mm.LOGON, logon_body(req, nonce=nonce))
        for _ in range(2):  # the second gets the first one's answer, which its nonce keeps
            self.assertEqual(mm.LOGGED_BODY.unpack(self.one(logon, A_AT, 5.0, mm.LOGGED))[1], 0)
        self.assertEqual(self.logon(B_AT, B, tag=b"AYANE", now=5.0)[1], 0)  # nor does a first logon
        # A logon keeps nothing in the cache, so it never costs anyone a cached answer.
        self.assertEqual((self.server.live_cache, self.server.cache_keys), (full, {}))

    def test_a_captured_logon_cannot_be_replayed(self):
        self.logon()
        req, known, nonce = self.challenge(now=5.0)
        captured = logon_body(req, nonce=nonce, state=0x13)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.LOGON, captured), A_AT, 5.0, mm.LOGGED))[1], 0)

        def replayed(sender, now):
            return mm.LOGGED_BODY.unpack(self.one(live(mm.LOGON, captured), sender, now, mm.LOGGED))[1]

        # From another socket there is no challenge, and one that socket asks for has another nonce.
        self.assertEqual(replayed(C_AT, 5.5), mm.E_ACCESSDENIED)
        self.assertEqual(self.challenge(C_AT, A, 6.0, req)[0], req)
        self.assertEqual(replayed(C_AT, 6.0), mm.E_ACCESSDENIED)
        self.assertIs(self.server.by_endpoint[A_AT], self.server.accounts[A])
        self.assertNotIn(C_AT, self.server.by_endpoint)
        # From its own socket a repeat gets the first answer again while its nonce lasts,
        # which logs nobody on a second time, and is refused after.
        self.assertEqual(replayed(A_AT, 6.0), 0)
        self.assertEqual(self.server.accounts[A].seen, 5.0)
        self.assertEqual(replayed(A_AT, 5.0 + mm.CHALLENGE_SECONDS), mm.E_ACCESSDENIED)

    def test_a_challenge_is_answered_once_and_expires(self):
        self.logon()
        req, known, nonce = self.challenge(now=1.0)
        self.assertEqual(self.challenge(now=1.5, req=req)[2], nonce)  # a resent CHALLENGE: the same nonce
        self.server.live_cache.clear()
        self.assertEqual(self.challenge(now=1.5, req=req)[2], nonce)  # even when no answer was kept
        body = self.one(live(mm.LOGON, logon_body(req, nonce=nonce)), A_AT, 2.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(body)[1], 0)
        # The same nonce under another request id, or for another LOGON under its own: refused.
        other = self.one(live(mm.LOGON, logon_body(req + 1, nonce=nonce)), A_AT, 2.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(other)[1], mm.E_ACCESSDENIED)
        other = self.one(live(mm.LOGON, logon_body(req, nonce=nonce, state=0x13)), A_AT, 2.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(other)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.server.accounts[A].state, 0)
        # The LOGON it answered, said again, gets that answer again, with no cache to keep it.
        self.assertEqual(self.one(live(mm.LOGON, logon_body(req, nonce=nonce)), A_AT, 2.5, mm.LOGGED), body)
        self.assertEqual(self.server.accounts[A].seen, 2.0)
        # One for another XUID does not serve this one, and one left unanswered runs out.
        req, known, nonce = self.challenge(A_AT, B, now=3.0)
        late = self.one(live(mm.LOGON, logon_body(req, nonce=nonce)), A_AT, 3.0, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(late)[1], mm.E_ACCESSDENIED)
        req, known, nonce = self.challenge(now=4.0)
        late = self.one(live(mm.LOGON, logon_body(req, nonce=nonce)), A_AT, 4.0 + mm.CHALLENGE_SECONDS, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(late)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.server.challenges, {})

    def test_challenges_are_capped_per_address_and_in_all(self):
        # An address past its share of unanswered challenges drops its own oldest.
        other = (A_AT[0], A_AT[1] + 1)  # another socket behind the same address
        first = self.challenge(other, B, now=1.5, req=99)
        for index in range(mm.CHALLENGES_PER_ADDRESS + 4):
            self.challenge(now=1.5, req=100 + index)
        self.assertEqual(len(self.server.challenges), mm.CHALLENGES_PER_ADDRESS)
        self.assertEqual(len(self.server.challenge_keys[A_AT[0]]), mm.CHALLENGES_PER_ADDRESS)
        body = self.one(live(mm.LOGON, logon_body(99, B, nonce=first[2])), other, 1.5, mm.LOGGED)
        self.assertEqual(mm.LOGGED_BODY.unpack(body)[1], mm.E_ACCESSDENIED)  # its oldest went
        # A table full of other addresses' drops the oldest of all, so a flood cannot keep players out.
        self.server.challenges = {((f"x{i}", 1), b"", b""): (A, bytes(16), 1e9, None)
                                  for i in range(mm.MAX_CHALLENGES)}
        self.server.challenge_keys = {}
        self.assertEqual(self.logon(B_AT, B, now=3.0)[1], 0)
        self.assertEqual(len(self.server.challenges), mm.MAX_CHALLENGES)
        self.assertNotIn((("x0", 1), b"", b""), self.server.challenges)
        self.assertEqual(len(self.server.challenge_keys[B_AT[0]]), 1)  # kept with its answer until it ends
        # Answered or not, a nonce runs out, and its address's note with it.
        self.server.challenges = {key: value for key, value in self.server.challenges.items() if key[0] == B_AT}
        self.challenge(C_AT, C, now=4.0)
        self.server.sweep(4.0 + mm.CHALLENGE_SECONDS)
        self.assertEqual((self.server.challenges, self.server.challenge_keys), ({}, {}))

    def test_heartbeats_keep_a_session_alive(self):
        self.logon()
        self.logon(B_AT, B, tag=b"AYANE")
        self.put(now=0.0)
        registered = self.server.registered
        for beat in range(1, 9):  # every 5 s, each a CHALLENGE and the LOGON that answers it
            self.assertEqual(self.logon(now=5.0 * beat)[1], 0)
        self.assertEqual(self.server.registered, registered)
        self.assertIsNotNone(self.server.online_at(A_AT, 40.0 + mm.LIVE_SECONDS))
        self.assertIsNone(self.server.online_at(B_AT, 40.0))  # B said nothing since its logon
        self.assertEqual(len(self.server.sessions), 1)  # A's, still there for a search

    def test_a_session_is_created_updated_found_and_deleted(self):
        self.logon()
        self.logon(B_AT, B, tag=b"AYANE")
        req, hresult, kid, key = self.put(attrs=b"\xaa" * 8)
        self.assertEqual(hresult, 0)
        self.assertNotEqual(kid, NO_KID)
        self.assertEqual(len(key), 16)
        self.assertNotEqual(self.put(slots=(8, 0, 0, 0))[2], kid)  # each create is its own session
        body = self.one(live(mm.FIND, find_body(self.next_request(), kid)), B_AT, 0.0, mm.RESULT)
        found = self.row(body)
        self.assertEqual((found[1], found[3]), (0, 1))
        self.assertEqual(found[4][0], kid)  # kid
        self.assertEqual(found[4][1], key)  # key
        self.assertEqual(found[4][2], A)  # host
        self.assertEqual(found[4][3][:6], b"KASUMI")
        self.assertEqual(found[4][4], 0x0a010001)  # the host's virtual address
        self.assertEqual(found[4][5:9], (1, 7, 0, 0))  # slots
        self.assertEqual(found[4][9], 8)  # attribute length
        self.assertEqual(body[mm.RESULT_BODY.size + mm.RESULT_ROW.size:], b"\xaa" * 8)  # attributes
        self.assertEqual(self.put(kid=kid, slots=(8, 0, 0, 0))[1], 0)  # update
        self.assertEqual(self.search(B_AT)[0][3], 0)  # no open slot, so not listed
        self.assertEqual(self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(8, kid)), A_AT, 0.0,
                                              mm.DONE)), (8, 0))
        self.assertEqual(self.row(self.one(live(mm.FIND, find_body(9, kid)), B_AT, 0.0, mm.RESULT))[1],
                         mm.E_INVALIDARG)
        self.assertEqual(self.put(sender=B_AT, kid=kid, req=10)[1], mm.E_INVALIDARG)  # not B's session
        self.assertEqual(self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(11, kid)), B_AT, 0.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)

    def test_a_zero_session_id_logs_off(self):
        self.logon()
        self.logon(B_AT, B, tag=b"AYANE")
        self.put()
        self.assertEqual(len(self.search(B_AT)), 1)
        self.assertEqual(self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(50, NO_KID)), A_AT, 1.0,
                                              mm.DONE)), (50, 0))
        self.assertEqual(self.search(B_AT, now=1.0)[0][3], 0)  # the session went with its host
        self.assertIsNone(self.server.accounts[A].endpoint)  # offline at once
        self.assertEqual(self.put(now=1.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.logon(now=2.0)[1], 0)  # and logs on again as before

    def test_search_takes_only_the_same_build_other_hosts_and_open_slots_newest_first(self):
        self.online()
        first = self.put(now=0.0)[2]
        second = self.put(sender=C_AT, now=1.0, slots=(0, 2, 2, 0))[2]
        # C logs on again with another build, as a patched runner would; its new session is not listed.
        self.logon(C_AT, C, now=2.0, digest=OTHER_BUILD)
        self.put(sender=C_AT, now=2.0, req=3)
        self.put(sender=B_AT, now=3.0, slots=(8, 0, 0, 0))  # full
        rows = self.search(B_AT, now=4.0, req=9)
        self.assertEqual([row[4][0] for row in rows], [second, first])
        self.assertEqual([row[2] for row in rows], [0, 1])  # index
        self.assertEqual({row[3] for row in rows}, {2})  # total
        own = self.search(A_AT, now=4.0, req=10)
        self.assertEqual([row[4][0] for row in own], [second])  # never its own session
        self.assertEqual(own[0][3], 1)

    def optimatch(self, *slots, sender=B_AT, now=10.0):
        """An OptiMatch search with the game's seven filters, and the kids it lists."""
        rows = self.search(sender, now=now, procedure=mm.SEARCH_PROCEDURE, filters=search_filters(*slots))
        return [row[4][0] for row in rows if row[4] is not None]

    def test_a_search_stops_at_one_page_of_the_newest_sessions(self):
        self.online()
        for index in range(mm.MAX_RESULTS + 5):
            kid = struct.pack(">Q", index + 1)
            self.server.add_session(mm.LiveSession(kid, bytes(16), self.server.accounts[A], BUILD, (1, 7, 0, 0),
                                                   b"", float(index)))
        rows = self.search(B_AT, now=1.0)
        self.assertEqual([struct.unpack(">Q", row[4][0])[0] for row in rows],
                         list(range(mm.MAX_RESULTS + 5, 5, -1)))  # newest first, 25 of 30
        self.assertEqual({row[3] for row in rows}, {mm.MAX_RESULTS})

    def test_sessions_born_together_list_a_player_then_the_lower_round_trip_first(self):
        self.online()
        a, c = self.server.accounts[A], self.server.accounts[C]
        a.rtt_samples, c.rtt_samples = [80], [20]
        for index, (host, slots, born) in enumerate(((a, (0, 7, 0, 0), 5.0), (a, (1, 7, 0, 0), 5.0),
                                                     (c, (1, 7, 0, 0), 5.0), (a, (0, 7, 0, 0), 6.0))):
            self.server.add_session(mm.LiveSession(struct.pack(">Q", index + 1), bytes(16), host, BUILD, slots,
                                                   b"", born))

        def listed():
            return [struct.unpack(">Q", row[4][0])[0] for row in self.search(B_AT, now=7.0)]

        self.assertEqual(listed(), [4, 3, 2, 1])  # newest first still; then a player, then 20 ms before 80
        c.rtt_samples = []
        self.assertEqual(listed(), [4, 2, 3, 1])  # a known round trip before none

    def test_a_heartbeat_times_its_first_answer_and_keeps_the_median_of_five(self):
        self.logon(now=0.0)
        account = self.server.accounts[A]
        self.assertIsNone(account.rtt_ms)  # answered the instant it was asked: nothing to time
        medians = []
        for start, delay in ((10, 0.125), (20, 0.875), (30, 0.25), (40, 2.0), (50, 0.5), (60, 1.5)):
            req, _, nonce = self.challenge(now=float(start))
            logon = live(mm.LOGON, logon_body(req, A, nonce=nonce))
            self.one(logon, A_AT, start + delay, mm.LOGGED)
            self.one(logon, A_AT, start + delay + 0.5, mm.LOGGED)  # a resend is no second sample
            medians.append(account.rtt_ms)
        # 125, 875, 250, 1000 (capped), 500, 1000: the sixth pushes the first out.
        self.assertEqual(medians, [125, 875, 250, 875, 500, 875])
        self.assertEqual(account.rtt_samples, [875, 250, 1000, 500, 1000])
        # A resent CHALLENGE skips the sample so a lost NONCE does not inflate RTT with resend delay.
        req, _, nonce = self.challenge(now=70.0)
        self.challenge(now=70.5, req=req)
        self.one(live(mm.LOGON, logon_body(req, A, nonce=nonce)), A_AT, 70.55, mm.LOGGED)
        self.assertEqual(account.rtt_samples, [875, 250, 1000, 500, 1000])

    def test_the_gamertag_and_session_indexes_follow_accounts_and_sessions(self):
        self.logon(A_AT, A, tag=b"KASUMI")
        self.assertEqual(self.logon(B_AT, B, tag=b"kasumi")[4][:7], b"kasumi1")  # a name is taken whatever its case
        self.logon(C_AT, C, tag=b"HAYATE")
        self.assertEqual(self.server.tags_lower, {b"kasumi": {A}, b"kasumi1": {B}, b"hayate": {C}})
        kid = self.put(now=2.0)[2]
        self.assertEqual(self.server.sessions_by_host, {A: {kid}})
        self.assertTrue(self.server.hosts_session(self.server.accounts[A]))
        self.assertFalse(self.server.hosts_session(self.server.accounts[B]))
        self.send(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), kid)), A_AT, 3.0)
        self.assertEqual(self.server.sessions_by_host, {})
        self.assertFalse(self.server.hosts_session(self.server.accounts[A]))
        # An evicted account frees its name and takes its sessions with it.
        self.put(now=4.0)
        victim = self.server.accounts[A]
        victim.seen = -mm.LIVE_SECONDS - 1.0
        self.assertTrue(self.server.evict_account(100.0))
        self.assertNotIn(b"kasumi", self.server.tags_lower)
        self.assertEqual((self.server.sessions, self.server.sessions_by_host), ({}, {}))
        # A store reload fills the index too.
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server.store, self.server.dirty = path, True
            self.server.save(1.0)
            self.assertEqual(mm.Matchmaker(store=path, random_bytes=self.random).tags_lower,
                             {b"kasumi1": {B}, b"hayate": {C}})

    def test_optimatch_lists_only_the_sessions_whose_settings_it_asks_for(self):
        self.online()
        narrow = self.put(now=0.0, attrs=attributes(first=2, second=1, ranks=(5, 12), voice=1, language=3))[2]
        wide = self.put(now=1.0, attrs=attributes(first=4, second=0, ranks=(0, 19)))[2]
        unstated = self.put(sender=C_AT, now=2.0, attrs=attributes(first=5, second=1, ranks=(13, 19), voice=2,
                                                                 language=5))[2]
        # Quick Match sends the same procedure with every wildcard: the list as it was.
        self.assertEqual([row[4][0] for row in self.search(B_AT, now=10.0)], [unstated, wide, narrow])
        self.assertEqual(self.optimatch(3, None, None, 19, 0, None, None), [unstated, wide, narrow])
        # OptiMatch's own settings: mode, the create page's first two, rank, voice, language.
        matched = self.search(B_AT, now=10.0, procedure=1, filters=search_filters(3, 2, 1, 19, 0, 1, 3))
        self.assertEqual([(row[4][0], row[3]) for row in matched], [(narrow, 1)])  # the total counts the matches
        self.assertEqual(self.optimatch(3, 4, 0, 19, 0, 2, None), [wide])

    def test_optimatch_compares_the_whole_eight_byte_attribute(self):
        self.online()
        self.put(now=0.0, attrs=attributes(first=2 | 1 << 32))  # not the 2 it asks for
        self.assertEqual(self.optimatch(3, 2, None, 19, 0, None, None), [])
        # The record's value is 8 bytes too, so the same high dword matches.
        wide = mm.SEARCH_FILTER.pack(0, 0, 2 | 1 << 32)
        filters = search_filters(3, None, None, 19, 0, None, None)
        filters = filters[:mm.SEARCH_FILTER.size] + wide + filters[2 * mm.SEARCH_FILTER.size:]
        rows = self.search(B_AT, now=10.0, procedure=mm.SEARCH_PROCEDURE, filters=filters)
        self.assertEqual(len([row for row in rows if row[4] is not None]), 1)

    def test_a_session_that_states_no_voice_or_language_takes_any(self):
        self.online()
        english = self.put(now=0.0, attrs=attributes(voice=1, language=3))[2]
        unstated = self.put(now=1.0, attrs=attributes())[2]  # both zero, as a host who takes any sends them
        other = self.put(sender=C_AT, now=2.0, attrs=attributes(voice=2, language=5))[2]
        self.assertEqual(self.optimatch(3, None, None, 19, 0, None, 3), [unstated, english])
        self.assertEqual(self.optimatch(3, None, None, 19, 0, 2, None), [other, unstated])

    def test_optimatch_meets_a_session_whose_rank_range_overlaps_its_own(self):
        self.online()
        middle = self.put(now=0.0, attrs=attributes(ranks=(5, 12)))[2]
        any_rank = self.put(now=1.0, attrs=attributes(ranks=(0, 19)))[2]
        top = self.put(sender=C_AT, now=2.0, attrs=attributes(ranks=(13, 19)))[2]
        self.assertEqual(self.optimatch(3, None, None, 6, 0, None, None), [any_rank, middle])
        self.assertEqual(self.optimatch(3, None, None, 19, 19, None, None), [top, any_rank])
        self.assertEqual(self.optimatch(3, None, None, 19, 0, None, None), [top, any_rank, middle])

    def test_a_search_this_server_does_not_understand_lists_every_open_session(self):
        self.online()
        first = self.put(now=0.0, attrs=attributes(first=2))[2]
        second = self.put(sender=C_AT, now=1.0, attrs=attributes(first=4))[2]
        everything = lambda filters: [row[4][0] for row in self.search(
            B_AT, now=10.0, procedure=1, filters=filters)]
        self.assertEqual(everything(bytes(16)), [second, first])  # not seven records
        self.assertEqual(everything(struct.pack("<4I", 0x00100000, 0, 1, 0) * 7), [second, first])  # not one it writes
        self.assertEqual(everything(search_filters(3, 2, 0, 19, 0, None, None)), [first])  # and its own still filters

    def test_a_session_that_carries_no_attributes_is_never_excluded(self):
        self.online()
        bare = self.put(now=0.0, attrs=b"")[2]
        self.assertEqual([row[4][0] for row in self.search(B_AT, now=10.0)], [bare])
        self.assertEqual(self.optimatch(3, None, None, 19, 0, None, None), [bare])
        self.assertEqual(self.optimatch(3, 1, None, 19, 0, None, None), [bare])

    def test_search_lists_only_sessions_with_a_public_open_slot(self):
        self.online()
        kid = self.put(now=0.0, slots=(1, 0, 2, 2))[2]  # an invite-only session
        self.assertEqual(self.search(B_AT, now=0.1)[0][3], 0)
        self.put(kid=kid, slots=(0, 2, 2, 2), now=0.2)  # a public slot opens
        self.assertEqual([row[4][0] for row in self.search(B_AT, now=0.3)], [kid])

    def test_find_shows_an_invite_only_session_only_to_its_host_members_and_invited(self):
        self.online()
        kid = self.put(now=0.0, slots=(1, 0, 2, 2))[2]  # an invite-only session

        def found(sender, now):
            return self.row(self.one(live(mm.FIND, find_body(self.next_request(), kid)), sender, now, mm.RESULT))[1]

        self.assertEqual(found(A_AT, 0.1), 0)  # its host
        self.assertEqual(found(B_AT, 0.1), mm.E_INVALIDARG)  # not invited
        self.logon(A_AT, A, now=0.2, state=0x13, kid=kid)  # A plays in it
        self.server.add_friend(A, B)
        self.assertFalse(self.friends(B_AT, 0.2)[0][5] & mm.FRIEND_JOINABLE)
        self.assertEqual(self.outcome(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)),
                                      A_AT, 0.3), 0)
        self.assertEqual(found(B_AT, 0.4), 0)  # invited
        self.assertTrue(self.friends(B_AT, 0.4)[0][5] & mm.FRIEND_JOINABLE)
        self.assertEqual(found(C_AT, 0.4), mm.E_INVALIDARG)  # the invite is B's alone
        self.logon(C_AT, C, now=0.5, state=0x13, kid=kid)  # C only claims to be in it
        self.assertEqual(found(C_AT, 0.5), mm.E_INVALIDARG)
        self.server.invites[(B, C)] = mm.Invite(kid, None, 0.5)  # an invite not from its host
        self.assertEqual(found(C_AT, 0.5), mm.E_INVALIDARG)
        self.assertEqual(self.outcome(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 5, B, kid=kid)),
                                      A_AT, 0.6), 0)  # revoked
        self.assertEqual(found(B_AT, 0.7), mm.E_INVALIDARG)

    def test_a_hosts_invites_stop_at_the_friend_cap(self):
        self.online()
        kid = self.put(now=0.0)[2]
        for index in range(mm.MAX_FRIENDS - 1):
            self.server.invites[(A, 1 << 62 | index)] = mm.Invite(kid, None, 0.0)
        invite = lambda xuid: self.outcome(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, xuid, kid=kid)),
                                           A_AT, 1.0)
        self.assertEqual(invite(B), 0)  # the 100th is the last
        self.assertEqual(self.server.invites.sent_by(A), mm.MAX_FRIENDS)
        self.assertEqual(invite(C), mm.E_FAIL)
        self.assertNotIn((A, C), self.server.invites)
        self.assertEqual(invite(B), 0)  # updating an existing invite at the cap still succeeds
        self.assertEqual(self.server.invites.sent_by(A), mm.MAX_FRIENDS)

    def test_a_players_friend_requests_stop_at_the_friend_cap(self):
        self.online()
        for index in range(mm.MAX_FRIENDS - 1):
            self.server.requests[(A, 1 << 62 | index)] = 0.0
        ask = lambda xuid: self.outcome(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 1, xuid)), A_AT, 1.0)
        self.assertEqual(ask(B), 0)  # the 100th is the last
        self.assertEqual(self.server.requests.sent_by(A), mm.MAX_FRIENDS)
        self.assertEqual(ask(C), mm.E_FAIL)
        self.assertNotIn((A, C), self.server.requests)
        self.assertEqual(ask(B), 0)  # re-sending an existing request at the cap still succeeds
        self.assertEqual(self.server.requests.sent_by(A), mm.MAX_FRIENDS)

    def test_connect_pairs_a_host_and_a_joiner_and_feeds_the_live_relay(self):
        self.online()
        self.put(now=0.0)  # A hosts, so B may learn A's address
        ina = {xuid: struct.unpack(">I", self.server.accounts[xuid].ina)[0] for xuid in (A, B, C)}
        answers = dict((to, packet) for packet, to in
                       self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), B_AT, 0.0))
        self.assertEqual(sorted(answers), sorted([A_AT, B_AT]))
        pair = self.server.live_pairs[mm.pair_key(A, B)]
        tokens = set()
        for to, packet in answers.items():
            other = A if to == B_AT else B
            peer_ina, public, lan, token, relay = mm.LPEER_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)
            self.assertEqual(packet[5], mm.LPEER)
            self.assertEqual(peer_ina, ina[other])
            self.assertEqual(public, mm.endpoint(A_AT if other == A else B_AT))
            self.assertEqual(lan, bytes(6))  # LOGON carries no LAN endpoint
            # A pair token, not the socket nonce that only the server should see.
            self.assertNotIn(token, (nonce(A_AT), nonce(B_AT)))
            tokens.add(token)
        self.assertEqual(tokens, {pair.token})  # the same token to both players
        # One CONNECT is not both players meeting: only B connected, so neither
        # may write the other's stats yet.
        self.assertNotIn(frozenset((A, B)), self.server.met)
        # A LIVE_RELAY names where it goes; the server forwards it as RELAY
        # and replaces the sender's virtual address with the one it knows.
        claimed = guest(ina=0x0a0100ff, port=51234)
        expected = claimed[:5] + self.server.accounts[B].ina + claimed[9:]
        self.assertEqual(self.send(live_relaying(ina[A], ina=0x0a0100ff, port=51234), B_AT, 1.0),
                         [(mm.header(mm.RELAY) + nonce(A_AT) + expected, A_AT)])
        claimed = guest(ina=0x0a0100ff, port=1000)
        expected = claimed[:5] + self.server.accounts[A].ina + claimed[9:]
        self.assertEqual(self.send(live_relaying(ina[B], ina=0x0a0100ff), A_AT, 1.0),
                         [(mm.header(mm.RELAY) + nonce(B_AT) + expected, B_AT)])
        # The host connects back to the joiner, who hosts nothing of its own:
        # now both have connected, and each may write the other's stats.
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[B])), A_AT, 1.5)), 2)
        self.assertEqual(self.server.met[frozenset((A, B))], 1.5)
        # Nobody else: an unknown address, oneself, an idle player who hosts
        # nothing, and a player of another build.
        self.assertEqual(self.send(live(mm.CONNECT, connect_body(self.next_request(), 0x0a0100ff)), A_AT, 1.0), [])
        self.assertEqual(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), A_AT, 1.0), [])
        self.assertEqual(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[C])), A_AT, 1.0), [])
        self.server.accounts[C].digest = OTHER_BUILD
        self.put(sender=C_AT, now=2.0)
        self.assertEqual(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[C])), A_AT, 1.0), [])
        self.server.accounts[C].digest = BUILD
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[C])), A_AT, 2.0)), 2)
        self.assertEqual(self.server.connects, 3)
        # A pair that expires is a new pair, with a new token.
        old = pair.token
        later = 2.0 + mm.PAIR_SECONDS + 1.0
        self.logon(A_AT, A, now=later)  # its packet sweeps the expired pair away
        self.logon(B_AT, B, now=later)
        self.put(now=later)  # A hosts again
        self.assertNotIn(mm.pair_key(A, B), self.server.live_pairs)
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), B_AT, later)), 2)
        self.assertNotEqual(self.server.live_pairs[mm.pair_key(A, B)].token, old)

    def join(self, sender, xuid, kid, now, proof=None):
        """A member's heartbeat after joining: the game's presence names the session (0x2a1340)."""
        self.logon(sender, xuid, proof=proof, now=now, state=mm.PRESENCE_SESSION | 3, kid=kid)

    def members(self, kid, xuids, now, sender=A_AT):
        """The host's MEMBERS: the players its game's session table holds (g_session_players)."""
        body = mm.MEMBERS_BODY.pack(self.next_request(), kid, len(xuids)) + struct.pack(f">{len(xuids)}Q", *xuids)
        self.assertEqual(self.send(live(mm.MEMBERS, body), sender, now), [])

    def connector(self, xuids):
        """CONNECT from a sender to a player by XUID."""
        ina = {xuid: struct.unpack(">I", self.server.accounts[xuid].ina)[0] for xuid in xuids}
        return lambda sender, target, now: self.send(
            live(mm.CONNECT, connect_body(self.next_request(), ina[target])), sender, now)

    def test_members_of_one_session_reach_each_other_without_hosting(self):
        self.online()
        kid = self.put(now=0.0)[2]  # A hosts the lobby
        add = self.connector((A, B, C))

        # B joins: its presence names the session, it asks the host and A answers,
        # and the host's game lists it.
        self.join(B_AT, B, kid, 0.0)
        self.assertEqual(len(add(B_AT, A, 0.0)), 2)
        self.assertEqual(len(add(A_AT, B, 0.1)), 2)
        self.members(kid, [A, B], 0.1)
        # C CONNECTs the host but is not in the session: pairing with a host is
        # not membership, so neither may learn the other's address.
        self.assertEqual(len(add(C_AT, A, 0.2)), 2)
        self.assertEqual(add(C_AT, B, 0.25), [])
        self.assertEqual(add(B_AT, C, 0.25), [])
        # Nor is naming the session in its own presence: the host's game has not let C in.
        self.join(C_AT, C, kid, 0.26)
        self.assertEqual(add(C_AT, B, 0.27), [])
        self.assertEqual(add(B_AT, C, 0.27), [])
        # A list from anyone but the host is not taken.
        self.members(kid, [A, B, C], 0.28, sender=B_AT)
        self.assertEqual(add(C_AT, B, 0.29), [])
        # A list longer than the game's 8 slots, or cut short, is malformed.
        self.assertFalse(mm.live_members_ok(mm.MEMBERS_BODY.pack(1, kid, 9) + bytes(72)))
        self.assertFalse(mm.live_members_ok(mm.MEMBERS_BODY.pack(1, kid, 2) + bytes(8)))
        # C joins: the host's game lists it.
        self.members(kid, [A, B, C], 0.3)

        # B and C are now both members: they may pair, though neither hosts, and
        # the pair becomes a full one when C answers.
        answers = add(B_AT, C, 0.5)
        self.assertEqual(sorted(to for _, to in answers), sorted([B_AT, C_AT]))
        self.assertEqual(len(add(C_AT, B, 0.6)), 2)
        self.assertIn(frozenset((B, C)), self.server.met)

        # A lobby idle past PAIR_SECONDS: the members' heartbeats keep their host
        # pairs alive for relay fallback, and a fresh sibling pair still succeeds.
        del self.server.live_pairs[mm.pair_key(B, C)]
        later = 0.6
        while later < mm.PAIR_SECONDS + 20.0:
            later += 5.0
            for sender, xuid in ((A_AT, A), (B_AT, B), (C_AT, C)):
                self.join(sender, xuid, kid, later)
            self.server.sweep(later)
        self.assertIn(mm.pair_key(B, A), self.server.live_pairs)
        self.assertIn(mm.pair_key(C, A), self.server.live_pairs)
        self.assertEqual(len(add(B_AT, C, later)), 2)

        # The host ending the session ends the membership: a fresh pair needs it again.
        del self.server.live_pairs[mm.pair_key(B, C)]
        self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), kid)), A_AT, 1.0,
                           mm.DONE))
        self.assertEqual(add(B_AT, C, 1.1), [])

    def test_sibling_pair_survives_past_pair_seconds_and_host_migration(self):
        fourth = proof_for(bytes((3,)) * 32)
        d = xuid_for(fourth)
        d_at = ("203.0.113.44", 50004)
        self.online()
        self.logon(d_at, d, proof=fourth, tag=b"RYU", now=0.0)
        kid1 = self.put(now=0.0)[2]  # A hosts the initial lobby
        add = self.connector((A, B, C, d))

        # B and C join A's lobby and pair with A and with each other.
        self.join(B_AT, B, kid1, 0.0)
        self.join(C_AT, C, kid1, 0.0)
        self.assertEqual(len(add(B_AT, A, 0.0)), 2)
        self.assertEqual(len(add(C_AT, A, 0.0)), 2)
        self.members(kid1, [A, B, C], 0.1)
        self.assertEqual(len(add(B_AT, C, 0.2)), 2)
        self.assertEqual(len(add(C_AT, B, 0.2)), 2)

        # Past PAIR_SECONDS on kid1, heartbeats keep the sibling pair (B, C) alive too.
        later = 0.2
        while later < mm.PAIR_SECONDS + 20.0:
            later += 5.0
            for sender, xuid in ((A_AT, A), (B_AT, B), (C_AT, C)):
                self.join(sender, xuid, kid1, later)
            self.logon(d_at, d, proof=fourth, tag=b"RYU", now=later)
            self.server.sweep(later)
        self.assertIn(mm.pair_key(B, C), self.server.live_pairs)

        # A leaves and host migrates to C (kid2); B moves to kid2 without re-CONNECTing C.
        self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), kid1)), A_AT, later,
                           mm.DONE))
        kid2 = self.put(sender=C_AT, now=later)[2]
        self.join(C_AT, C, kid2, later)
        self.join(B_AT, B, kid2, later)
        # D joins the migrated lobby and CONNECTs the new host C; C reports [C, B, D].
        self.join(d_at, d, kid2, later, proof=fourth)
        self.assertEqual(len(add(d_at, C, later)), 2)
        self.assertEqual(len(add(C_AT, d, later)), 2)
        self.members(kid2, [C, B, d], later, sender=C_AT)
        # B's pair with C survived migration, so B and D are recognized as session siblings.
        self.assertEqual(len(add(B_AT, d, later + 1.0)), 2)
        self.assertEqual(len(add(d_at, B, later + 1.0)), 2)
        # A repeated CONNECT between current siblings also refreshes pair.used.
        bc_pair = self.server.live_pairs[mm.pair_key(B, C)]
        self.assertEqual(len(add(B_AT, C, later + 10.0)), 2)
        self.assertEqual(bc_pair.used, later + 10.0)

    def test_listed_members_pair_without_a_host_pair(self):
        self.online()
        fourth = proof_for(bytes((4,)) * 32)
        d = xuid_for(fourth)
        d_at = ("198.51.100.40", 4000)
        self.logon(d_at, d, proof=fourth, now=0.0)
        kid = self.put(now=0.0)[2]
        add = self.connector((A, B, C, d))
        # B has no live_pairs entry with host A (e.g. after a server restart or host
        # change); C connects A, and A lists all three in MEMBERS.
        self.join(A_AT, A, kid, 0.0)
        self.join(B_AT, B, kid, 0.0)
        self.join(C_AT, C, kid, 0.1)
        self.assertEqual(len(add(C_AT, A, 0.1)), 2)
        self.members(kid, [A, B, C], 0.1)
        self.assertEqual(len(add(C_AT, B, 0.2)), 2)
        self.assertEqual(len(add(B_AT, C, 0.25)), 2)
        # Listing a bystander who does not report presence in kid cannot force a pair.
        self.members(kid, [A, B, C, d], 0.25)
        self.assertEqual(add(B_AT, d, 0.3), [])
        self.assertEqual(add(A_AT, d, 0.3), [])

    def test_members_of_a_hosts_two_sessions_are_not_siblings(self):
        self.online()
        first = self.put(now=0.0)[2]
        second = self.put(now=0.0)[2]
        self.assertNotEqual(first, second)
        add = self.connector((A, B, C))
        self.join(B_AT, B, first, 0.0)
        self.join(C_AT, C, second, 0.0)
        self.members(first, [A, B], 0.0)
        self.members(second, [A, C], 0.0)
        self.assertEqual(len(add(B_AT, A, 0.1)), 2)
        self.assertEqual(len(add(C_AT, A, 0.1)), 2)
        self.assertEqual(add(B_AT, C, 0.2), [])

    def test_chat_broadcasts_to_session_filters_slurs_mutes_and_deduplicates(self):
        self.online()
        kid = self.put(now=0.0)[2]  # A hosts
        add = self.connector((A, B, C))
        self.join(B_AT, B, kid, 0.1)
        self.assertEqual(len(add(B_AT, A, 0.1)), 2)
        self.members(kid, [A, B], 0.2)  # B is in session; C is an outsider

        def send_chat(sender, text, now, req=None):
            req_id = self.next_request() if req is None else req
            body = mm.CHAT_BODY.pack(req_id, kid, len(text)) + text
            return req_id, self.send(live(mm.CHAT, body), sender, now)

        # Outsider C cannot chat in A's lobby.
        _, replies = send_chat(C_AT, b"hello", 0.3)
        self.assertEqual(len(replies), 1)
        self.assertEqual(mm.DONE_BODY.unpack(replies[0][0][14:])[1], mm.E_INVALIDARG)

        # B sends a clean message: A and B receive CHAT_MSG, C does not.
        req_id, replies = send_chat(B_AT, b"gg wp!", 0.4)
        self.assertEqual(replies[0][0][5], mm.DONE)
        self.assertEqual(mm.DONE_BODY.unpack(replies[0][0][14:])[1], 0)
        msgs = [(dst, pkt[14:]) for pkt, dst in replies[1:] if pkt[5] == mm.CHAT_MSG]
        self.assertEqual({dst for dst, _ in msgs}, {A_AT, B_AT})
        for _, mbody in msgs:
            mkid, xuid, tag, mlen = mm.CHAT_MSG_BODY.unpack_from(mbody)
            self.assertEqual((mkid, xuid, tag.rstrip(b"\0"), mlen, mbody[mm.CHAT_MSG_BODY.size:]),
                             (kid, B, self.server.accounts[B].gamertag, 6, b"gg wp!"))

        # Resending the exact same request id returns cached DONE without rebroadcasting.
        _, retry_replies = send_chat(B_AT, b"gg wp!", 0.5, req=req_id)
        self.assertEqual(len(retry_replies), 1)
        self.assertEqual(retry_replies[0][0][5], mm.DONE)
        self.assertEqual(mm.DONE_BODY.unpack(retry_replies[0][0][14:]), (req_id, mm.HRESULT_OK))

        # Slurs are dropped server-side with no broadcast.
        _, slur_replies = send_chat(B_AT, b"n i g g e r", 0.6)
        self.assertEqual(len(slur_replies), 1)
        self.assertEqual(mm.DONE_BODY.unpack(slur_replies[0][0][14:])[1], mm.E_INVALIDARG)

        # Muted sender is skipped for the muting recipient.
        self.server.mutes.setdefault(A, set()).add(B)
        _, muted_replies = send_chat(B_AT, b"can you hear me?", 0.7)
        muted_dsts = {dst for pkt, dst in muted_replies[1:] if pkt[5] == mm.CHAT_MSG}
        self.assertEqual(muted_dsts, {B_AT})

        # A member who switched to another session cannot chat in the old lobby even before MEMBERS updates.
        self.join(B_AT, B, b"OTHERKID", 0.8)
        _, stale_replies = send_chat(B_AT, b"left already", 0.85)
        self.assertEqual(len(stale_replies), 1)
        self.assertEqual(mm.DONE_BODY.unpack(stale_replies[0][0][14:])[1], mm.E_INVALIDARG)

        # Rate limit blocks flooding past CHAT_PER_WINDOW, including rejected attempts.
        for i in range(mm.CHAT_PER_WINDOW - 1):
            _, r = send_chat(A_AT, f"line {i}".encode(), 1.0 + i * 0.1)
            self.assertEqual(mm.DONE_BODY.unpack(r[0][0][14:])[1], 0)
        _, rejected = send_chat(A_AT, b"   ", 1.45)
        self.assertEqual(mm.DONE_BODY.unpack(rejected[0][0][14:])[1], mm.E_INVALIDARG)
        _, flood = send_chat(A_AT, b"too fast", 1.6)
        self.assertEqual(mm.DONE_BODY.unpack(flood[0][0][14:])[1], mm.E_FAIL)

    def test_members_behind_one_router_pair_past_the_address_cap(self):
        router = "198.51.100.20"
        fourth = proof_for(bytes((3,)) * 32)
        d = xuid_for(fourth)
        members = {B: ((router, 1001), None), C: ((router, 1002), None), d: ((router, 1003), fourth)}
        self.logon(A_AT, A, now=0.0)
        for xuid, (sender, proof) in members.items():
            self.logon(sender, xuid, proof=proof, now=0.0)
        kid = self.put(now=0.0)[2]
        add = self.connector((A, B, C, d))
        with mock.patch.object(mm, "PAIRS_PER_ADDRESS", 3):
            for xuid, (sender, proof) in members.items():
                self.join(sender, xuid, kid, 0.1, proof)
                self.assertEqual(len(add(sender, A, 0.2)), 2)
            self.members(kid, [A, *members], 0.2)
            self.assertEqual(self.server.live_pairs_at(router), 3)  # the cap: the host pairs fill it
            for first, second in ((B, C), (B, d), (C, d)):
                self.assertEqual(len(add(members[first][0], second, 0.3)), 2)
            self.assertEqual(self.server.live_pairs_at(router), 3)  # member pairs do not count

    def test_a_repeated_connect_does_not_extend_a_meeting(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 0.0)
        pair = self.server.live_pairs[mm.pair_key(A, B)]
        self.assertIsNone(pair.met)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 0.0)
        self.assertEqual(pair.met, 0.0)
        self.assertEqual(self.server.met[frozenset((A, B))], 0.0)
        # B connects again while A still hosts: the pair stays, the meeting does not move.
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 10.0)), 2)
        self.assertEqual(pair.used, 10.0)
        self.assertEqual(pair.met, 0.0)
        # Six hours on, with the pair kept alive by its own traffic, another
        # CONNECT does not make the meeting newer than the first one.
        later = mm.MET_SECONDS + 1.0
        self.server.accounts[A].seen = later
        self.server.accounts[B].seen = later
        pair.used = later - 1.0
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, later)), 2)
        self.assertEqual(pair.met, 0.0)
        self.assertNotIn(frozenset((A, B)), self.server.met)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A,
                                                                           ((1, 1, 1),))), B_AT, later, mm.DONE))[1],
                         mm.E_ACCESSDENIED)

    def test_a_rematch_renews_the_meeting(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 0.0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 0.0)
        self.assertEqual(self.server.met[frozenset((A, B))], 0.0)
        # The pair lapses; hours later the two meet again in a new one.
        later = mm.MET_SECONDS - 600.0
        self.logon(A_AT, A, now=later)
        self.logon(B_AT, B, now=later)
        self.put(now=later)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, later)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, later)
        self.assertEqual(self.server.met[frozenset((A, B))], later)
        # So past six hours from the first match, a stat write is still allowed.
        after = mm.MET_SECONDS + 300.0
        self.logon(A_AT, A, now=after)
        self.logon(B_AT, B, now=after)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A,
                                                                           ((1, 1, 1),))), B_AT, after, mm.DONE))[1],
                         0)

    def test_the_pair_cap_counts_only_pairs_an_address_opened(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        # Others' pairs with A fill nothing of A's own allowance.
        for index in range(mm.PAIRS_PER_ADDRESS):
            self.server.live_pairs[mm.pair_key(A, 1 << 61 | index)] = mm.LivePair(0.0, bytes(8), "192.0.2.200")
        self.assertEqual(self.server.live_pairs_at(A_AT[0]), 0)
        self.put(sender=B_AT, now=0.5)  # B hosts; A may still join it
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 1.0)), 2)
        self.assertEqual(self.server.live_pairs_at(A_AT[0]), 1)
        self.assertEqual(self.server.live_pairs_at(B_AT[0]), 0)
        self.assertIsNotNone(ina_a)

    def test_a_connect_keeps_a_pair_only_while_the_other_hosts(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 0.0)
        pair = self.server.live_pairs[mm.pair_key(A, B)]
        later = 30.0
        self.logon(A_AT, A, now=later)  # the sweep drops the old session
        self.logon(B_AT, B, now=later)
        kid = self.put(now=later)[2]  # A hosts again
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, later)
        self.assertEqual(pair.used, later)  # the other player still hosts
        self.assertEqual(self.done(self.one(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), kid)),
                                            A_AT, later, mm.DONE))[1], 0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, later + 1.0)
        self.assertEqual(pair.used, later)  # a one-sided CONNECT no longer keeps it
        # Relay traffic does.
        self.assertEqual(len(self.send(live_relaying(ina_a), B_AT, later + 2.0)), 1)
        self.assertEqual(pair.used, later + 2.0)

    def test_connect_relay_only_hides_the_endpoints(self):
        self.server.relay_only = True
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        answers = dict((to, packet) for packet, to in
                       self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 0.0))
        token = self.server.live_pairs[mm.pair_key(A, B)].token
        for packet in answers.values():
            _, public, lan, peer_token, relay = mm.LPEER_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)
            self.assertEqual((public, lan, relay), (bytes(6), bytes(6), 1))
            self.assertEqual(peer_token, token)
            self.assertNotEqual(peer_token, bytes(8))
        claimed = guest(port=51234)
        expected = claimed[:5] + self.server.accounts[B].ina + claimed[9:]
        self.assertEqual(self.send(live_relaying(ina_a, port=51234), B_AT, 1.0),
                         [(mm.header(mm.RELAY) + nonce(A_AT) + expected, A_AT)])

    def lan(self, sender, address, port, now):
        """A client's LAN_ENDPOINT, which nothing answers."""
        body = mm.LAN_ENDPOINT_BODY.pack(self.next_request(), socket.inet_aton(address), port)
        self.assertEqual(self.send(live(mm.LAN_ENDPOINT, body), sender, now), [])

    def lan_lpeers(self, sender, target_ina, now):
        """The LAN endpoint field of each LPEER a CONNECT gives, by receiver."""
        return {to: mm.LPEER_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)[2] for packet, to in
                self.send(live(mm.CONNECT, connect_body(self.next_request(), target_ina)), sender, now)}

    def test_a_lan_endpoint_goes_only_to_a_player_behind_the_same_address(self):
        neighbour = (A_AT[0], A_AT[1] + 1)  # B behind A's router
        self.logon(A_AT, A, now=0.0)
        self.logon(neighbour, B, tag=b"AYANE", now=0.0)
        self.logon(C_AT, C, tag=b"HAYATE", now=0.0)
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        self.lan(A_AT, "192.168.1.20", 47701, 0.5)
        a_lan = socket.inet_aton("192.168.1.20") + struct.pack(">H", 47701)
        # B shares A's public address, so it hears A's LAN endpoint; A hears zeros, as B sent none.
        self.assertEqual(self.lan_lpeers(neighbour, ina_a, 1.0), {neighbour: a_lan, A_AT: bytes(6)})
        # C is behind another address and never hears it.
        self.assertEqual(self.lan_lpeers(C_AT, ina_a, 1.0), {C_AT: bytes(6), A_AT: bytes(6)})
        # A zero port clears it, and so does a new socket.
        self.lan(A_AT, "192.168.1.20", 0, 1.5)
        self.assertIsNone(self.server.accounts[A].lan_endpoint)
        self.lan(A_AT, "192.168.1.20", 47701, 2.0)
        self.assertEqual(self.server.accounts[A].lan_endpoint, a_lan)
        self.logon((A_AT[0], 50000), A, now=2.5)
        self.assertIsNone(self.server.accounts[A].lan_endpoint)
        # Relay-only never hands out an endpoint.
        self.server.relay_only = True
        self.put(sender=(A_AT[0], 50000), now=3.0)
        self.lan((A_AT[0], 50000), "192.168.1.20", 50000, 3.0)
        self.assertEqual(set(self.lan_lpeers(neighbour, ina_a, 3.5).values()), {bytes(6)})
        # Nobody offline sets one.
        self.lan(("192.0.2.200", 1), "10.0.0.2", 1, 3.5)

    def search_qos(self, sender, target_ina, body, now):
        return self.send(live(mm.SEARCH_QOS, struct.pack(">I", target_ina) + body), sender, now)

    def test_search_qos_reaches_a_joinable_host_and_only_its_answer_comes_back(self):
        self.online()
        ina = {xuid: self.server.accounts[xuid].ina for xuid in (A, B, C)}
        number = {xuid: struct.unpack(">I", value)[0] for xuid, value in ina.items()}
        kid = self.put(now=0.0)[2]  # A hosts a public session
        probe, answer = bytes((7, 0, 2, 1, 0)), bytes((7, 0, 2, 1, 1))
        # B's probe reaches A stamped with B's virtual address, never an endpoint.
        self.assertEqual(self.search_qos(B_AT, number[A], probe, 1.0),
                         [(mm.header(mm.SEARCH_QOS) + nonce(A_AT) + ina[B] + probe, A_AT)])
        # A's answer goes back once; a repeat, or one nobody asked for, goes nowhere.
        self.assertEqual(self.search_qos(A_AT, number[B], answer, 1.1),
                         [(mm.header(mm.SEARCH_QOS) + nonce(B_AT) + ina[A] + answer, B_AT)])
        self.assertEqual(self.search_qos(A_AT, number[B], answer, 1.2), [])
        self.assertEqual(self.search_qos(A_AT, number[C], answer, 1.2), [])
        # An answer after the probe expired is dropped.
        self.search_qos(B_AT, number[A], probe, 2.0)
        self.assertEqual(self.search_qos(A_AT, number[B], answer, 2.0 + mm.QOS_SECONDS), [])
        # Only a host with a session the searcher may join: not C, who hosts nothing,
        # not an invite-only session, and not another build.
        self.assertEqual(self.search_qos(B_AT, number[C], probe, 8.0), [])
        self.put(now=8.0, kid=kid, slots=(1, 0, 0, 1))
        self.assertEqual(self.search_qos(B_AT, number[A], probe, 8.0), [])
        self.put(now=8.0, kid=kid)
        self.server.accounts[B].digest = OTHER_BUILD
        self.assertEqual(self.search_qos(B_AT, number[A], probe, 8.0), [])
        self.server.accounts[B].digest = BUILD
        # A wrong size and a stale cookie are refused; nothing is cached.
        self.assertEqual(self.search_qos(B_AT, number[A], probe[:4], 8.0), [])
        self.assertEqual(self.send(live(mm.SEARCH_QOS, struct.pack(">I", number[A]) + probe), B_AT, 8.0,
                                   cookie=bytes(mm.TOKEN))[0][0][5], mm.COOKIE)
        self.assertNotIn(mm.SEARCH_QOS, {key[3] for key in self.server.live_cache})
        # Capped per address.
        sent = sum(len(self.search_qos(B_AT, number[A], bytes((seq, 0, 0, 0, 0)), 9.5))
                   for seq in range(mm.QOS_PER_SECOND + 3))
        self.assertEqual(sent, mm.QOS_PER_SECOND)

    def test_lan_endpoint_accepts_only_private_cgnat_and_link_local_ipv4(self):
        self.logon(A_AT, A, now=0.0)
        for allowed in ("10.0.0.5", "172.16.4.2", "192.168.1.9", "100.64.0.1", "169.254.1.2"):
            self.lan(A_AT, allowed, 47701, now=0.0)
            self.assertEqual(self.server.accounts[A].lan_endpoint,
                             socket.inet_aton(allowed) + struct.pack(">H", 47701), allowed)
        for refused in ("0.0.0.0", "127.0.0.1", "8.8.8.8", "172.32.0.1", "224.0.0.1", "255.255.255.255"):
            self.lan(A_AT, "192.168.1.9", 47701, now=0.0)
            self.lan(A_AT, refused, 47701, now=0.0)
            self.assertIsNone(self.server.accounts[A].lan_endpoint, refused)

    def test_search_qos_replies_do_not_consume_host_cap_and_pending_is_capped_per_searcher(self):
        host_ina = self.logon(A_AT, A, now=0.0)[2]
        searcher_ina = self.logon(B_AT, B, now=0.0)[2]
        third_ina = self.logon(C_AT, C, now=0.0)[2]
        self.assertEqual(self.put(A_AT, now=0.0)[1], 0)
        with mock.patch.object(mm, "QOS_PER_SECOND", 10), mock.patch.object(mm, "QOS_PENDING_PER_SEARCHER", 2):
            for seq in (1, 2):
                body = struct.pack(">HBBB", 1, 0, seq, 0)
                self.assertEqual(len(self.search_qos(B_AT, host_ina, body, 0.0)), 1)
            self.assertEqual(self.search_qos(B_AT, host_ina, struct.pack(">HBBB", 1, 0, 3, 0), 0.0), [])
            self.assertEqual(len(self.search_qos(C_AT, host_ina, struct.pack(">HBBB", 2, 0, 1, 0), 0.0)), 1)
            for target, tag, seq in ((searcher_ina, 1, 1), (searcher_ina, 1, 2), (third_ina, 2, 1)):
                self.assertEqual(len(self.search_qos(A_AT, target, struct.pack(">HBBB", tag, 0, seq, 1), 0.0)), 1)
            self.assertEqual(self.server.qos_counts.get(A_AT[0], 0), 0)
            self.assertEqual(self.server.qos_pending, {})
            self.assertEqual(self.server.qos_pending_by_searcher, {})
    def test_connect_is_capped_per_address(self):
        self.online()
        self.put(sender=B_AT, now=0.0)  # B hosts
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        paired = sum(bool(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 1.0))
                     for _ in range(mm.CONNECTS_PER_SECOND + 3))
        self.assertEqual(paired, mm.CONNECTS_PER_SECOND)
        self.assertTrue(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 2.5))

    def test_a_live_relay_needs_a_pair_a_cookie_and_its_datagram(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina = {xuid: struct.unpack(">I", self.server.accounts[xuid].ina)[0] for xuid in (A, B, C)}
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), B_AT, 0.0)
        # No pair: C may not relay through A or B, nor write a pair into being.
        self.assertEqual(self.send(live_relaying(ina[A]), C_AT, 1.0), [])
        self.assertEqual(self.send(live_relaying(ina[B]), C_AT, 1.0), [])
        # A stale cookie gets COOKIE only and is forwarded nowhere.
        self.assertEqual(self.send(live_relaying(ina[A]), B_AT, 1.0, cookie=bytes(mm.TOKEN)),
                         [(mm.header(mm.COOKIE) + nonce(B_AT) + self.server.cookie(B_AT, 0), B_AT)])
        # Bad magic, an unknown kind and a body too short for a datagram are dropped.
        for datagram in (guest(magic=b"XXXX"), guest(version=0), guest(version=5), guest()[:10]):
            self.assertEqual(self.send(live(mm.LIVE_RELAY, struct.pack(">I", ina[A]) + datagram), B_AT, 1.0), [])
        # A pair's own direction cap drops, and a repeated cookie still answers.
        forwarded = sum(len(self.send(live_relaying(ina[A]), B_AT, 1.5))
                        for _ in range(mm.RELAY_PER_SECOND + 3))
        self.assertEqual(forwarded, mm.RELAY_PER_SECOND)
        # A punch (kind 2) crosses the relay as a game datagram does, so a switch to it reaches the peer.
        punch = guest(version=2, payload=bytes(8))
        expected = punch[:5] + self.server.accounts[B].ina + punch[9:]
        self.assertEqual(self.send(live(mm.LIVE_RELAY, struct.pack(">I", ina[A]) + punch), B_AT, 2.6),
                         [(mm.header(mm.RELAY) + nonce(A_AT) + expected, A_AT)])
        # A QoS probe (kind 3) does too, in both directions: without it a relayed lobby never gets a ping.
        probe = guest(version=3, payload=bytes(8))
        for sender, to, claimed in ((B_AT, A_AT, ina[A]), (A_AT, B_AT, ina[B])):
            expected = probe[:5] + self.server.accounts[B if sender == B_AT else A].ina + probe[9:]
            self.assertEqual(self.send(live(mm.LIVE_RELAY, struct.pack(">I", claimed) + probe), sender, 3.6),
                             [(mm.header(mm.RELAY) + nonce(to) + expected, to)])
        # Host Opus voice (kind 4) crosses too, so relayed players hear each other.
        voice = guest(version=4, payload=bytes((1, 0, 1)) + b"opus")
        for sender, to, claimed in ((B_AT, A_AT, ina[A]), (A_AT, B_AT, ina[B])):
            expected = voice[:5] + self.server.accounts[B if sender == B_AT else A].ina + voice[9:]
            self.assertEqual(self.send(live(mm.LIVE_RELAY, struct.pack(">I", claimed) + voice), sender, 4.6),
                             [(mm.header(mm.RELAY) + nonce(to) + expected, to)])

    def lpeers(self, answers):
        """Each answer's addressee and its LPEER or LPEER6 body, unpacked after its kind."""
        found = {}
        for packet, to in answers:
            body = mm.LPEER_BODY if packet[5] == mm.LPEER else mm.LPEER6_BODY
            found[to] = (packet[5],) + body.unpack_from(packet, mm.ASKED - mm.TOKEN)
        return found

    def test_an_ipv6_pair_gets_lpeer6_with_its_public_endpoints(self):
        self.logon(A6_AT, A, now=0.0)
        self.logon(B6_AT, B, now=0.0)
        self.put(sender=A6_AT, now=0.0)
        ina = {xuid: struct.unpack(">I", self.server.accounts[xuid].ina)[0] for xuid in (A, B)}
        found = self.lpeers(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), B6_AT, 0.0))
        token = self.server.live_pairs[mm.pair_key(A, B)].token
        for to, other, other_at in ((B6_AT, A, A6_AT), (A6_AT, B, B6_AT)):
            self.assertEqual(found[to], (mm.LPEER6, ina[other], 6, socket.inet_pton(socket.AF_INET6, other_at[0]),
                                         other_at[1], 0, bytes(16), 0, token, 0))
        # The relay carries IPv6 players' datagrams as it does IPv4 ones'.
        claimed = guest(port=1000)
        expected = claimed[:5] + self.server.accounts[B].ina + claimed[9:]
        self.assertEqual(self.send(live_relaying(ina[A]), B6_AT, 1.0),
                         [(mm.header(mm.RELAY) + nonce(A6_AT) + expected, A6_AT)])

    def test_relay_only_hides_ipv6_endpoints_too(self):
        self.server.relay_only = True
        self.logon(A6_AT, A, now=0.0)
        self.logon(B6_AT, B, now=0.0)
        self.put(sender=A6_AT, now=0.0)
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        found = self.lpeers(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B6_AT, 0.0))
        self.assertEqual(set(found), {A6_AT, B6_AT})
        for intro in found.values():
            self.assertEqual((intro[0], intro[2:5], intro[-1]), (mm.LPEER6, (0, bytes(16), 0), 1))

    def test_an_ipv4_and_an_ipv6_player_meet_on_the_relay(self):
        self.logon(A_AT, A, now=0.0)
        self.logon(B6_AT, B, now=0.0)
        self.put(sender=A_AT, now=0.0)
        ina = {xuid: struct.unpack(">I", self.server.accounts[xuid].ina)[0] for xuid in (A, B)}
        found = self.lpeers(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina[A])), B6_AT, 0.0))
        token = self.server.live_pairs[mm.pair_key(A, B)].token
        # No endpoint either way, since neither can punch to the other; the
        # IPv4 player's LPEER is one an older client reads.
        self.assertEqual(found[A_AT], (mm.LPEER, ina[B], bytes(6), bytes(6), token, 1))
        self.assertEqual(found[B6_AT], (mm.LPEER6, ina[A], 0, bytes(16), 0, 0, bytes(16), 0, token, 1))
        for sender, to, destination in ((B6_AT, A_AT, ina[A]), (A_AT, B6_AT, ina[B])):
            claimed = guest()
            expected = claimed[:5] + self.server.accounts[B if sender == B6_AT else A].ina + claimed[9:]
            self.assertEqual(self.send(live_relaying(destination), sender, 1.0),
                             [(mm.header(mm.RELAY) + nonce(to) + expected, to)])

    def test_ipv6_caps_count_a_whole_slash_64(self):
        self.assertEqual(mm.source(("2001:db8::1", 1)), mm.source(("2001:db8::ffff:2", 2)))
        self.assertNotEqual(mm.source(("2001:db8::1", 1)), mm.source(("2001:db8:0:1::1", 1)))
        self.assertEqual(mm.source(A_AT), A_AT[0])

    def test_a_mapped_ipv4_sender_is_plain_ipv4(self):
        self.assertEqual(mm.normalize_sender(("::ffff:203.0.113.7", 47701, 0, 0)), A_AT)
        self.assertEqual(mm.normalize_sender(A_AT), A_AT)
        self.assertEqual(mm.normalize_sender(("2001:db8::7", 47701, 0, 0)), A6_AT)
        # Keyed as before: the cookie of a mapped sender is its IPv4 one, and an
        # IPv6 sender's covers its whole address.
        self.assertEqual(len(mm.endpoint(A6_AT)), 18)
        self.assertEqual(self.server.cookie(mm.normalize_sender(("::ffff:203.0.113.7", 47701, 0, 0)), 0),
                         self.server.cookie(A_AT, 0))
        self.assertNotEqual(self.server.cookie(A6_AT, 0), self.server.cookie(B6_AT, 0))

    def test_the_cached_cookie_follows_the_epoch_and_the_endpoint(self):
        self.online()
        self.put(now=0.0)
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 0.0)
        self.assertEqual(len(self.send(live_relaying(ina_a), B_AT, 1.0)), 1)  # caches epoch 0's cookie
        later = mm.COOKIE_SECONDS + 1.0
        self.logon(A_AT, A, now=later)
        self.logon(B_AT, B, now=later)
        stale = self.server.cookie(B_AT, 0)  # last epoch's cookie is still taken, with a fresh one sent back
        answers = self.send(live_relaying(ina_a), B_AT, later, cookie=stale)
        self.assertEqual([packet[5] for packet, _ in answers], [mm.RELAY, mm.COOKIE])
        self.assertEqual(answers[1][0][-mm.TOKEN:], self.server.cookie(B_AT, 1))
        self.assertEqual(self.server.accounts[B].cookie_cache[0], 1)
        # Moved to another port, B is told its new cookie, not the old endpoint's cached one.
        moved = (B_AT[0], B_AT[1] + 1)
        self.assertEqual(self.logon(moved, B, now=later)[1], 0)
        answers = self.send(live_relaying(ina_a), moved, later, cookie=bytes(mm.TOKEN))
        self.assertEqual(answers, [(mm.header(mm.COOKIE) + nonce(moved) + self.server.cookie(moved, 1), moved)])

    def test_friends_requests_answers_removal_and_push(self):
        self.online()
        self.assertEqual(self.friends()[0][2:], (0, 0, bytes(16), 0, 0, bytes(8)))  # total, then an empty row
        pushed = self.send(live(mm.FRIEND_OP, friend_op_body(7, 1, A)), B_AT, 0.0)  # B asks A
        self.assertEqual([(packet[5], to) for packet, to in pushed], [(mm.DONE, B_AT), (mm.PUSH, A_AT)])
        self.assertEqual(mm.PUSH_BODY.unpack_from(pushed[1][0], mm.ASKED - mm.TOKEN), (1, B, NO_KID))
        row = self.friends()[0]
        self.assertEqual((row[3], row[5]), (B, mm.FRIEND_ONLINE | mm.FRIEND_RECEIVED_REQUEST))
        answered = self.send(live(mm.FRIEND_OP, friend_op_body(8, 2, B, 1)), A_AT, 0.0)
        self.assertEqual(mm.PUSH_BODY.unpack_from(answered[1][0], mm.ASKED - mm.TOKEN), (1, A, NO_KID))
        self.assertEqual(self.friends()[0][5], mm.FRIEND_ONLINE)
        self.assertEqual(self.friends(B_AT)[0][5], mm.FRIEND_ONLINE)
        self.send(live(mm.FRIEND_OP, friend_op_body(9, 3, B)), A_AT, 0.0)
        self.assertEqual(self.friends()[0][2:], (0, 0, bytes(16), 0, 0, bytes(8)))
        # A request to an unknown account, and an answer to one that is not there, are refused.
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(10, 1, 0x1234)), A_AT, 0.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(11, 2, C, 1)), A_AT, 0.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(12, 9, B)), A_AT, 0.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)

    def test_a_request_in_both_directions_makes_friends(self):
        self.online()
        self.send(live(mm.FRIEND_OP, friend_op_body(7, 1, B)), A_AT, 0.0)
        self.send(live(mm.FRIEND_OP, friend_op_body(8, 1, A)), B_AT, 0.0)  # the answer is implicit
        self.assertEqual(self.friends()[0][5], mm.FRIEND_ONLINE)
        self.assertEqual(self.server.requests, {})

    def test_game_invites_are_pushed_answered_and_show_on_the_friend(self):
        self.online()
        kid = self.put(slots=(1, 7, 0, 0))[2]
        self.logon(A_AT, A, now=0.5, state=0x13, kid=kid)  # presence: in that session
        self.send(live(mm.FRIEND_OP, friend_op_body(7, 1, A)), B_AT, 0.0)  # B asks A
        self.send(live(mm.FRIEND_OP, friend_op_body(8, 2, B, 1)), A_AT, 0.0)  # A accepts
        invited = self.send(live(mm.FRIEND_OP, friend_op_body(9, 4, B, kid=kid)), A_AT, 1.0)
        self.assertEqual(mm.PUSH_BODY.unpack_from(invited[1][0], mm.ASKED - mm.TOKEN), (2, A, kid))
        playing = mm.FRIEND_ONLINE | mm.FRIEND_PLAYING | mm.FRIEND_JOINABLE
        self.assertEqual(self.friends()[0][5], mm.FRIEND_ONLINE | mm.FRIEND_SENT_INVITE)  # B is idle
        self.assertEqual(self.friends(B_AT)[0][5], playing | mm.FRIEND_RECEIVED_INVITE)  # A plays
        self.assertEqual(self.friends(B_AT)[0][7], kid)  # the friend's session
        accepted = self.send(live(mm.FRIEND_OP, friend_op_body(10, 6, A, 1, kid)), B_AT, 2.0)
        self.assertEqual(mm.PUSH_BODY.unpack_from(accepted[1][0], mm.ASKED - mm.TOKEN), (3, B, kid))
        self.assertEqual(self.friends()[0][5], mm.FRIEND_ONLINE | mm.FRIEND_INVITE_ACCEPTED)
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(11, 6, A, 0, kid)), B_AT, 2.5,
                                              mm.DONE))[1], mm.E_INVALIDARG)  # answered once already
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(12, 5, B, kid=kid)), A_AT, 3.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)  # nothing pending to revoke
        # A new invite can be revoked while it is still pending.
        self.assertEqual(self.outcome(live(mm.FRIEND_OP, friend_op_body(13, 4, B, kid=kid)), A_AT, 4.0), 0)
        self.assertEqual(self.outcome(live(mm.FRIEND_OP, friend_op_body(14, 5, B, kid=kid)), A_AT, 5.0), 0)
        self.assertEqual(self.outcome(live(mm.FRIEND_OP, friend_op_body(15, 5, B, kid=kid)), A_AT, 5.5),
                         mm.E_INVALIDARG)
        self.assertEqual(self.friends()[0][5], mm.FRIEND_ONLINE)
        self.assertEqual(self.friends(B_AT)[0][5], playing)
        # An invite names this player's own session.
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(16, 4, B, kid=b"\x09" * 8)), A_AT, 6.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)
        # An invite names this player's own session.
        self.assertEqual(self.done(self.one(live(mm.FRIEND_OP, friend_op_body(15, 4, B, kid=b"\x09" * 8)), A_AT, 6.0,
                                              mm.DONE))[1], mm.E_INVALIDARG)

    def test_presence_shows_playing_and_joinable(self):
        self.online()
        kid = self.put(slots=(1, 7, 0, 0))[2]
        self.logon(A_AT, A, now=1.0, state=0x13, kid=kid)  # in a session
        self.server.add_friend(A, B)
        row = self.friends(B_AT, now=2.0)[0]
        self.assertEqual(row[3], A)
        self.assertEqual(row[5], mm.FRIEND_ONLINE | mm.FRIEND_PLAYING | mm.FRIEND_JOINABLE)
        self.assertEqual(row[7], kid)
        self.put(kid=kid, slots=(8, 0, 0, 0))  # full: still playing, not joinable
        self.assertEqual(self.friends(B_AT, now=2.0)[0][5], mm.FRIEND_ONLINE | mm.FRIEND_PLAYING)
        self.assertEqual(self.friends(A_AT, now=2.0)[0][7], NO_KID)  # B is idle

    def test_mutes_are_served_and_capped(self):
        self.online()
        self.server.mutes[A] = set(range(1, 10))
        packet = self.one(live(mm.MUTES, mutes_body(7)), A_AT, 0.0, mm.MUTELIST)
        req, hresult, count = mm.MUTELIST_BODY.unpack_from(packet)
        self.assertEqual((req, hresult, count), (7, 0, 9))
        self.assertEqual(struct.unpack_from(">Q", packet, mm.MUTELIST_BODY.size)[0], 1)
        self.server.mutes[A] = set(range(1, mm.MAX_MUTELIST + 20))
        self.assertEqual(mm.MUTELIST_BODY.unpack_from(self.one(live(mm.MUTES, mutes_body(8)), A_AT, 0.0,
                                                              mm.MUTELIST))[2], mm.MAX_MUTELIST)
        self.assertEqual(mm.MUTELIST_BODY.unpack_from(self.one(live(mm.MUTES, mutes_body(9)), B_AT, 0.0,
                                                              mm.MUTELIST))[2], 0)

    def test_feedback_is_counted_once_per_sender(self):
        self.online()
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(7, B, 2)), A_AT, 0.0, mm.DONE)),
                         (7, 0))
        self.assertEqual(self.server.feedback[(B, 2)], {A})
        self.server.dirty = False
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(7, B, 2)), A_AT, 0.1, mm.DONE)),
                         (7, 0))  # the same request repeated is not counted twice
        req = self.next_request()
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(req, B, 2)), A_AT, 0.2, mm.DONE)),
                         (req, 0))  # nor is a new request from the same sender
        self.assertEqual(self.server.feedback[(B, 2)], {A})
        self.assertFalse(self.server.dirty)
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B, 2)), C_AT,
                                            0.3, mm.DONE))[1], 0)
        self.assertEqual(self.server.feedback[(B, 2)], {A, C})
        self.assertEqual(self.server.document()["feedback"], [{"xuid": B, "types": [[2, sorted((A, C))]]}])
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(8, 0x1234, 1)), A_AT, 0.4, mm.DONE))[1],
                         mm.E_INVALIDARG)

    def test_removing_a_sender_account_drops_it_from_feedback(self):
        self.online()
        self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B, 2)), A_AT, 0.0, mm.DONE)
        self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B, 2)), C_AT, 0.0, mm.DONE)
        self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), C, 3)), A_AT, 0.0, mm.DONE)
        self.server.accounts[B].seen = self.server.accounts[C].seen = 100.0  # only A is offline at 100 s
        self.assertTrue(self.server.evict_account(100.0))
        self.assertEqual(self.server.feedback, {(B, 2): {C}})  # C's set is gone with its only sender
        self.assertEqual(self.server.feedback_kinds, {B: {2}})

    def test_a_stat_read_holds_a_full_friends_list(self):
        def body(count):
            return mm.STAT_READ_BODY.pack(1, 2, count) + bytes(8 * count)
        self.assertTrue(mm.live_stat_read_ok(body(100)))  # the RANKINGS friends page asks for 100
        self.assertFalse(mm.live_stat_read_ok(body(101)))
        self.assertLessEqual(22 + len(body(100)), mm.MAX_PACKET)

    def test_stats_write_read_and_the_leaderboard(self):
        self.online()
        kid = self.put(slots=(1, 7, 0, 0))[2]
        self.logon(B_AT, B, now=1.0, state=0x13, kid=kid)
        # B joined A's session, and their clients CONNECTed, which is what
        # lets each write the other's row at the end of the fight.
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 1.0)), 2)
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 1.0)), 2)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(7, 1, A, ((1, 1, 100), (2, 1, 5)))),
                                            A_AT, 1.0, mm.DONE)), (7, 0))
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(8, 1, B, ((1, 1, 300),))), A_AT, 1.0,
                                            mm.DONE))[1], 0)  # the paired player's results, as the game writes both
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(9, 1, C, ((1, 1, 900),))), A_AT, 1.0,
                                            mm.DONE))[1], mm.E_ACCESSDENIED)
        rows = self.stats(req=10, now=2.0, xuids=(A, B))
        self.assertEqual([(row[0], row[2], row[3], row[4], row[5], row[7], row[8]) for row in rows],
                         [(10, 0, 2, 2, A, 2, 2), (10, 1, 2, 2, B, 1, 1)])
        self.assertEqual(mm.STAT_ITEM.unpack_from(rows[0][9], mm.ASKED - mm.TOKEN + mm.STATROW_BODY.size),
                         (1, 1, 100))
        leaders = self.leaders(req=11, now=2.0)
        self.assertEqual([(row[5], row[7]) for row in leaders], [(B, 1), (A, 2)])  # by rank, higher first
        self.assertEqual([row[4] for row in leaders], [2, 2])  # the board's total rows
        pivot = self.leaders(req=12, now=2.0, pivot=A)
        self.assertEqual([(row[5], row[7]) for row in pivot], [(A, 2)])
        self.assertEqual(self.leaders(req=13, now=2.0, board=9)[0][3], 0)  # an empty board says total 0
        self.assertEqual(self.leaders(req=14, now=2.0, board=9)[0][4], 0)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(15, 9, A, ())), A_AT, 2.0,
                                            mm.DONE))[1], 0)

    def test_a_leaderboard_pivot_with_no_row_gets_its_own_empty_row(self):
        self.online()
        # The game reads its own row before it writes a record. With no row at all
        # live_ranking_record_is_new_best (0x2b4ca0) answers 4 ("no row for the
        # local XUID") and the record is never queued: Survival and Time Attack
        # said "unable to renew your best record". The empty row is what it counts.
        empty = self.leaders(req=50, now=1.0, board=24, pivot=A)
        self.assertEqual([(row[0], row[5], row[7], row[4], row[8]) for row in empty], [(50, A, 1, 0, 0)])
        self.assertEqual(len(empty), 1)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 24, B, ((0xFFFE, 2, 300),))), B_AT, 1.0)
        late = self.leaders(req=51, now=2.0, board=24, pivot=A)
        self.assertEqual([(row[5], row[7], row[4], row[8]) for row in late], [(A, 2, 1, 0)])  # after the last rank
        # A list query has no pivot row and still lists only ranked players, so a
        # 0.5.0 client sees the same rows as before.
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=52, now=2.0, board=24)], [(B, 1)])
        # A pivot that is ranked gets the rows from its own rank down, as before.
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=53, now=2.0, board=24, pivot=B)], [(B, 1)])
        # The grade board is no record board: a player with no row there is not
        # listed as a player with 0 points.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 9, B, ((0xFFFE, 2, 9600),))), B_AT, 2.0)
        self.assertNotIn(A, [row[5] for row in self.leaders(req=54, now=3.0, board=9, pivot=A)])

    def test_a_board_ranks_by_its_rating_stat_signed_and_high_first(self):
        self.online()
        # Stat 0 is a profile byte, not a score: A leads on it and still loses.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, ((0, 1, 9000), (0xFFFE, 2, 100)))),
                  A_AT, 0.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, B, ((0, 1, 1), (0xFFFE, 2, 300)))),
                  B_AT, 0.0)
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=54, now=1.0)], [(B, 1), (A, 2)])
        # The score is signed: -2 is below 100, not 65534 or some large value.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, C, ((0xFFFE, 2, -2),))), C_AT, 0.0)
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=55, now=1.0)], [(B, 1), (A, 2), (C, 3)])
        # Equal scores keep the lower XUID first, so a board's order does not move between reads.
        for xuid in (A, B):
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 3, xuid, ((0xFFFE, 2, 50),))),
                      A_AT if xuid == A else B_AT, 1.0)
        self.assertEqual(self.server.board_tally(3)[0], [(1, min(A, B)), (2, max(A, B))])
        # A write without the score still appears, after every row that has one.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 2, B, ((0, 1, 1), (0xFFFE, 2, -2)))),
                  B_AT, 1.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 2, A, ((0, 1, 9000),))), A_AT, 1.0)
        self.assertEqual(self.server.board_tally(2)[0], [(1, B), (2, A)])

    def test_the_usage_boards_read_back_every_players_row_summed(self):
        self.online()
        self.server.wall = lambda: 1795775106.0  # 2026-11-27 10:25:06 UTC
        # Picks of characters 0 and 1 (stats 0 and 1) and their wins (15 and 16),
        # with the inverted date the game writes in -2; board 43 is every region.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 43, A,
                                                 ((0, 1, 3), (15, 1, 2), (0xFFFE, 2, 7)))), A_AT, 0.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 43, B,
                                                 ((0, 1, 1), (1, 1, 4), (16, 1, 1), (0xFFFE, 2, 9)))), B_AT, 0.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 44, B, ((1, 1, 6),))), B_AT, 0.0)
        def read(board, first=1):
            (packet, _), = self.send(live(mm.LEADERS, leaders_body(self.next_request(), board, A, first, 10)),
                                     A_AT, 1.0)
            row = mm.STATROW_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)
            base = mm.ASKED - mm.TOKEN + mm.STATROW_BODY.size
            return row, {item[0]: item[1:] for item in
                         (mm.STAT_ITEM.unpack_from(packet, base + i * mm.STAT_ITEM.size) for i in range(row[8]))}
        row, stats = read(39)
        self.assertEqual((row[3], row[4], row[5], row[7], row[8]), (1, 1, 0, 1, 32))  # one row, rank 1
        self.assertEqual([stats[i] for i in (0, 1, 2, 15, 16)], [(1, 4), (1, 4), (1, 0), (1, 2), (1, 1)])
        self.assertEqual(stats[30], (2, (2026 << 16 | 11 << 8 | 27) << 32 | 10 << 16 | 25))
        self.assertEqual(stats[0xFFFE], (2, 20261127102506))  # newest first, as rank 1 must be
        self.assertEqual(read(40)[1][1], (1, 6))  # NTSC-U sums its own board only
        self.assertEqual(read(39, first=2)[0][3:5], (0, 1))  # no rank past 1
        self.assertEqual(read(41)[0][3:5], (0, 0))  # nothing to sum is an empty board
        # A new row counts at the next read, and no row adds more than SUMMED_ROW_CAP.
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 43, C, ((2, 1, 1 << 40),))), C_AT, 2.0)
        self.assertEqual(read(39)[1][2], (1, mm.SUMMED_ROW_CAP))

    def test_summed_totals_kept_up_to_date_match_a_recount(self):
        self.online()
        def write(xuid, stats, sender):
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 43, xuid, stats)), sender, 0.0)
        def check():
            kept = list(self.server.summed[43])
            self.server.summed.clear()
            self.server.summed_row(0, 39, 1)
            self.assertEqual(kept, self.server.summed[43])
        write(A, ((0, 1, 3), (15, 1, 2), (0xFFFE, 2, 7)), A_AT)
        self.server.summed_row(0, 39, 1)  # the totals are kept from here
        write(B, ((0, 1, 1), (1, 1, 1 << 40), (2, 1, -5), (3, 1, 0)), B_AT)  # a new row, over the cap and below 1
        check()
        write(A, ((0, 1, 10), (1, 1, 1 << 20), (15, 2, 99), (29, 3, 0), (30, 1, 50)), A_AT)  # updates, kinds 2 and 3
        check()
        write(B, ((1, 1, 2), (2, 1, 4)), B_AT)  # down from the cap, up from below 1
        check()
        write(C, ((0, 1, 6),), C_AT)
        self.assertEqual(self.server.summed[43][0], 17)
        self.server.accounts[A].seen = self.server.accounts[C].seen = 100.0  # only B is offline at 100 s
        self.assertTrue(self.server.evict_account(100.0))
        check()
        self.assertEqual(self.server.summed[43][:3], [16, mm.SUMMED_ROW_CAP, 0])

    def test_every_usage_board_sums_its_own_source_board(self):
        self.online()
        for source, summed in ((35, 31), (36, 32), (37, 33), (38, 34), (43, 39), (44, 40), (45, 41), (46, 42)):
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), source, A, ((0, 1, source),))), A_AT, 0.0)
            (packet, _), = self.send(live(mm.LEADERS, leaders_body(self.next_request(), summed, A, 1, 10)), A_AT, 1.0)
            first = mm.ASKED - mm.TOKEN + mm.STATROW_BODY.size
            self.assertEqual(mm.STAT_ITEM.unpack_from(packet, first)[2], source, summed)
        # A request with no row capacity gets the empty answer, not rank 1.
        (packet, _), = self.send(live(mm.LEADERS, leaders_body(self.next_request(), 31, A, 1, 0)), A_AT, 1.0)
        self.assertEqual(mm.STATROW_BODY.unpack_from(packet, mm.ASKED - mm.TOKEN)[3:5], (0, 0))

    def test_a_player_with_no_record_reads_as_no_data(self):
        self.online()
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, B, ((1, 1, 5),))), B_AT, 0.0)
        # A has never written this board: no row, so its answer carries no stat at
        # all. A stat entry the game was not given stays at type 0, which it reads
        # as no data (ranking_row_to_profile_counters 0x29b590); zeros would not be.
        rows = self.stats(req=56, now=1.0, xuids=(B, A))
        req, hresult, index, total, board_total, xuid, gamertag, rank, count = rows[1][:9]
        self.assertEqual((req, hresult, index, total, board_total, xuid, rank, count),
                         (56, 0, 1, 2, 1, A, 0, 0))
        self.assertEqual(len(rows[1][9]), mm.ASKED - mm.TOKEN + mm.STATROW_BODY.size)  # the row and no stats
        self.assertNotIn((1, A), self.server.stats)
        self.assertEqual(rows[0][8], 1)  # B's own row still carries its stat

    def test_an_empty_stat_write_stores_nothing_and_takes_no_board(self):
        self.online()
        req = self.next_request()
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(req, 5, A, ())), A_AT, 0.0, mm.DONE)),
                         (req, 0))
        self.assertEqual((self.server.stats, self.server.boards_of, self.server.stats_by_board), ({}, {}, {}))
        for board in range(mm.MAX_BOARDS):
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), board, A, ((1, 1, board),))), A_AT, 0.0)
        # A full account can still send an empty record: it is a no-op, not a 48th
        # board's worth of space taken by a row that holds nothing.
        req = self.next_request()
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(req, mm.MAX_BOARDS, A, ())), A_AT, 0.0,
                                            mm.DONE)), (req, 0))
        self.assertEqual(len(self.server.boards_of[A]), mm.MAX_BOARDS)
        self.assertNotIn((mm.MAX_BOARDS, A), self.server.stats)
        self.assertNotIn(mm.MAX_BOARDS, self.server.stats_by_board)

    def test_feedback_is_kept_per_target_and_type_in_the_store(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.online()
            for sender, target, kind in ((A_AT, B, 2), (C_AT, B, 2), (A_AT, B, 5), (B_AT, C, 2)):
                req = self.next_request()
                self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(req, target, kind)), sender,
                                                    0.0, mm.DONE)), (req, 0))
            self.server.save(1.0)
            stored = json.loads(Path(path).read_text(encoding="utf-8"))
            expected = [{"xuid": B, "types": [[2, sorted((A, C))], [5, [A]]]}, {"xuid": C, "types": [[2, [B]]]}]
            self.assertEqual(stored["feedback"], sorted(expected, key=lambda row: row["xuid"]))
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(reloaded.feedback, {(B, 2): {A, C}, (B, 5): {A}, (C, 2): {B}})
            self.assertEqual(reloaded.feedback_kinds, {B: {2, 5}, C: {2}})
            # A full set takes no more senders, so a flood cannot grow the store without bound.
            with mock.patch.object(mm, "MAX_FEEDBACK_COUNT", 2):
                self.server.dirty = False
                req = self.next_request()
                self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(req, B, 2)), B_AT, 2.0,
                                                    mm.DONE)), (req, 0))
            self.assertEqual(self.server.feedback[(B, 2)], {A, C})
            self.assertFalse(self.server.dirty)  # nothing changed, so nothing to rewrite

    def test_only_a_type_3_value_must_be_a_finite_double(self):
        bits = {value: struct.unpack(">q", struct.pack(">d", value))[0] for value in (1.5, float("inf"), -float("inf"))}
        self.assertTrue(mm.sortable_stat((3, bits[1.5])))
        self.assertFalse(mm.sortable_stat((3, bits[float("inf")])))
        self.assertFalse(mm.sortable_stat((3, bits[-float("inf")])))
        self.assertTrue(mm.sortable_stat((2, bits[float("inf")])))  # the same bits as a LONGLONG
        self.assertEqual(mm.stat_number((3, bits[1.5])), 1.5)

    def test_a_non_finite_score_is_refused_and_an_empty_stored_row_is_dropped(self):
        self.online()
        nan = struct.unpack(">q", struct.pack(">d", float("nan")))[0]
        req = self.next_request()
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(req, 1, A, ((0xFFFE, 3, nan),))), A_AT,
                                            0.0, mm.DONE)), (req, mm.E_INVALIDARG))
        self.assertNotIn((1, A), self.server.stats)
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            Path(path).write_text(json.dumps({"version": 1, "stats": [
                {"board": 1, "xuid": A, "stats": [[0xFFFE, 3, nan]]},
                {"board": 2, "xuid": A, "stats": []}]}), encoding="utf-8")
            with contextlib.redirect_stderr(io.StringIO()):
                server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual((server.stats, server.boards_of), ({}, {}))

    def test_a_leaders_request_for_no_rows_gets_no_pivot_row(self):
        self.online()
        rows = self.leaders(board=24, pivot=A, count=0)
        self.assertEqual([row for row in rows if row[5] == A], [])

    def test_a_malformed_feedback_store_entry_is_skipped(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            # A sender XUID too big to carry, a type too big to carry, senders that are not a list
            # and a bad target each skip their entry.
            Path(path).write_text(json.dumps({"version": 1, "feedback": [
                                                  {"xuid": B, "types": [[2, [A]], [3, [2 ** 70]]]},
                                                  {"xuid": B, "types": [[5, "123"]]},
                                                  {"xuid": A, "types": [[4, [B, B, A]]]},
                                                  {"xuid": B, "types": [[2 ** 40, [A]]]},
                                                  {"xuid": 2 ** 64, "types": []}]}), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(server.feedback, {(A, 4): {A, B}})  # repeated senders in an entry count once
            self.assertIn("skipped 4 malformed entries", errors.getvalue())

    def test_a_loaded_feedback_set_keeps_only_so_many_senders(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            Path(path).write_text(json.dumps({"version": 1, "feedback": [{"xuid": A, "types": [[4, [A, B, C]]]}]}),
                                  encoding="utf-8")
            with mock.patch.object(mm, "MAX_FEEDBACK_COUNT", 2):
                server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(server.feedback, {(A, 4): set(sorted((A, B, C))[:2])})

    def test_a_feedback_store_over_the_type_cap_is_skipped_per_target(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            full = [[kind, [A]] for kind in range(mm.MAX_FEEDBACK_KINDS)]
            # Two entries for one target together pass the cap, so the second is
            # skipped; one entry over it alone is skipped whole, not cut down.
            Path(path).write_text(json.dumps({"version": 1, "feedback": [
                {"xuid": A, "types": full}, {"xuid": A, "types": [[99, [A]]]},
                {"xuid": B, "types": full + [[99, [A]]]}]}), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(sorted(server.feedback), [(A, kind) for kind in range(mm.MAX_FEEDBACK_KINDS)])
            self.assertIn("skipped 2 malformed entries", errors.getvalue())

    def test_a_stat_write_needs_a_pair_not_just_a_claimed_session(self):
        self.online()
        kid = self.put(now=0.0)[2]  # A hosts
        # B claims A's session but never CONNECTs: the server did not pair them,
        # so B cannot overwrite A's rankings.
        self.logon(B_AT, B, now=1.0, state=0x13, kid=kid)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(7, 1, A, ((1, 1, 1),))), B_AT, 1.0,
                                            mm.DONE))[1], mm.E_ACCESSDENIED)
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        ina_b = struct.unpack(">I", self.server.accounts[B].ina)[0]
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, 1.0)
        # One side's CONNECT introduces them but is not both meeting: the host
        # must CONNECT back before either may write the other's stats.
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(8, 1, A, ((1, 1, 1),))), B_AT, 1.0,
                                            mm.DONE))[1], mm.E_ACCESSDENIED)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, 1.0)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(9, 1, A, ((1, 1, 1),))), B_AT, 1.0,
                                            mm.DONE))[1], 0)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(10, 1, B, ((1, 1, 2),))), A_AT, 1.0,
                                            mm.DONE))[1], 0)
        # Six hours later the meeting is gone, even for two players who log on
        # again: only a new pair, both sides connecting, allows another write.
        later = mm.MET_SECONDS + mm.LIVE_SECONDS
        self.logon(A_AT, A, now=later)  # its packet sweeps the meeting away
        self.logon(B_AT, B, now=later)
        self.assertNotIn(frozenset((A, B)), self.server.met)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(11, 1, A, ((1, 1, 3),))), B_AT, later,
                                            mm.DONE))[1], mm.E_ACCESSDENIED)

    def test_an_account_keeps_only_so_many_stat_boards(self):
        self.online()
        # The game can address every board in 0..47 (its tables use 1 and 4..47).
        for board in range(48):
            self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), board, A,
                                                                               ((1, 1, board),))), A_AT, 0.0,
                                                mm.DONE))[1], 0)
        for board in range(48, mm.MAX_BOARDS):
            self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), board, A,
                                                                               ((1, 1, board),))), A_AT, 0.0,
                                                mm.DONE))[1], 0)
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), mm.MAX_BOARDS, A,
                                                                           ((1, 1, 1),))), A_AT, 0.0,
                                            mm.DONE))[1], mm.E_INVALIDARG)
        # A board the account already has still takes a later write.
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), 0, A,
                                                                           ((2, 1, 2),))), A_AT, 0.0,
                                            mm.DONE))[1], 0)
        self.assertEqual(sum(1 for (_, owner) in self.server.stats if owner == A), mm.MAX_BOARDS)

    def test_a_target_keeps_only_so_many_feedback_types(self):
        self.online()
        for kind in range(mm.MAX_FEEDBACK_KINDS):
            self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B, kind)),
                                                A_AT, 0.0, mm.DONE))[1], 0)
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B,
                                                                            mm.MAX_FEEDBACK_KINDS)),
                                            A_AT, 0.0, mm.DONE))[1], mm.E_INVALIDARG)
        self.assertEqual(self.done(self.one(live(mm.FEEDBACK, feedback_body(self.next_request(), B, 0)),
                                            A_AT, 0.0, mm.DONE))[1], 0)  # an existing type takes no repeat
        self.assertEqual(sum(len(senders) for senders in self.server.feedback.values()), mm.MAX_FEEDBACK_KINDS)

    def test_a_board_cache_keeps_its_ranks_right_after_a_write(self):
        self.online()
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, ((1, 1, 100),))), A_AT, 0.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, B, ((1, 1, 300),))), B_AT, 0.0)
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=8, now=1.0)], [(B, 1), (A, 2)])
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, ((1, 1, 400),))), A_AT, 2.0)
        self.assertEqual([(row[5], row[7]) for row in self.leaders(req=9, now=3.0)], [(A, 1), (B, 2)])
        self.assertEqual([row[7] for row in self.stats(req=10, now=3.0, xuids=(A, B))], [1, 2])

    def test_the_ranking_cache_stays_bounded(self):
        self.online()
        for board in range(mm.MAX_RANKINGS + 20):
            self.server.stats[(board, A)] = {0: (1, 1)}
            self.server.stats_by_board[board] = {A}
            self.server.board_tally(board)
        self.assertEqual(len(self.server.rankings), mm.MAX_RANKINGS)
        self.assertNotIn(0, self.server.rankings)  # the oldest made room

    def test_empty_boards_and_refused_reads_keep_the_ranking_cache(self):
        self.online()
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, ((0xFFFE, 2, 5),))), A_AT, 0.0)
        self.assertEqual(self.server.board_tally(1)[0], [(1, A)])
        for board in range(2, mm.MAX_RANKINGS + 20):
            self.assertEqual(self.server.board_tally(board)[0], [])
        for board in range(2, 20):
            self.assertEqual(self.leaders(board=board, now=0.5)[0][3:5], (0, 0))
        self.assertEqual(list(self.server.rankings), [1])
        # Nor does a read from a client that is not logged on rank anything, nor name the board's size.
        self.server.rankings.clear()
        stranger = ("192.0.2.200", 4000)
        for answers in (self.stats(stranger, now=0.5), self.leaders(stranger, now=0.5)):
            self.assertEqual([row[1:5] for row in answers], [(mm.E_ACCESSDENIED, 0, 0, 0)])
        self.assertEqual(self.server.rankings, {})

    def test_a_group_7_board_keeps_and_returns_its_62_entries(self):
        self.online()
        stats = group_7_stats()
        self.assertEqual(len(stats), 61)
        packet = live(mm.STAT_WRITE, write_body(20, 7, A, stats))
        # 22 header, nonce and cookie, 17 request to count, 11 a stat.
        self.assertEqual(len(packet), mm.ASKED + 17 + 61 * mm.STAT_ITEM.size)
        self.assertLessEqual(len(packet), mm.MAX_PACKET)
        self.assertEqual(self.done(self.one(packet, A_AT, 1.0, mm.DONE)), (20, 0))
        self.assertEqual(len(self.server.stats[(7, A)]), 61)
        self.assertEqual(self.server.stats[(7, A)][0xFFFE], (2, 1234567890123))

        rows = self.stats(req=21, now=2.0, board=7)
        self.assertEqual(len(rows), 1)
        req, hresult, index, total, board_total, xuid, gamertag, rank, count = rows[0][:9]
        self.assertEqual((req, hresult, index, total, board_total, xuid, rank, count),
                         (21, 0, 0, 1, 1, A, 1, 61))
        self.assertEqual(gamertag, b"KASUMI".ljust(16, b"\0"))  # the -3 pseudo entry's text
        body = mm.ASKED - mm.TOKEN + mm.STATROW_BODY.size
        items = [mm.STAT_ITEM.unpack_from(rows[0][9], body + i * mm.STAT_ITEM.size) for i in range(count)]
        self.assertEqual(items, stats)  # sorted by id: 0..59, then the score
        self.assertEqual(len(rows[0][9]), 14 + mm.STATROW_BODY.size + 61 * mm.STAT_ITEM.size)
        self.assertLessEqual(len(rows[0][9]), mm.MAX_PACKET)

        leaders = self.leaders(req=22, now=2.0, board=7)
        self.assertEqual([(row[5], row[7], row[8]) for row in leaders], [(A, 1, 61)])  # rank and gamertag too

    def test_friend_requests_and_invites_expire(self):
        self.online()
        kid = self.put(slots=(1, 7, 0, 0))[2]
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 1, B)), A_AT, 0.0)
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)), A_AT, 0.0)
        self.assertEqual(sorted(self.server.requests), [(A, B)])
        self.assertIn((A, B), self.server.invites)
        self.send(live(mm.FRIENDS, friends_body(self.next_request())), A_AT, mm.INVITE_SECONDS + 1.0)
        self.assertEqual(self.server.invites, {})  # ten minutes, as before
        self.assertIn((A, B), self.server.requests)  # a request lasts longer
        self.send(live(mm.FRIENDS, friends_body(self.next_request())), A_AT, mm.REQUEST_SECONDS + 1.0)
        self.assertEqual(self.server.requests, {})

    def test_a_repeated_live_request_gets_its_first_answer_again(self):
        self.logon()
        first = self.put(req=2)
        self.assertEqual(self.put(req=2), first)  # a lost SESSION_OK is not a second session
        self.assertEqual(len(self.server.sessions), 1)
        search = self.send(live(mm.SEARCH, search_body(3)), A_AT, 0.0)
        self.assertEqual(self.send(live(mm.SEARCH, search_body(3)), A_AT, 0.0), search)

    def test_live_requests_need_a_cookie_and_are_capped_per_address(self):
        self.logon()
        answered = self.send(live(mm.FRIENDS, friends_body(6)), A_AT, 0.0, cookie=bytes(mm.TOKEN))
        self.assertEqual([(packet[5], to) for packet, to in answered], [(mm.COOKIE, A_AT)])
        self.assertEqual(self.server.friends, {})
        # 100 Live packets from one address between sweeps; the rest is dropped.
        answered = sum(bool(self.send(live(mm.FRIENDS, friends_body(1000 + i)), A_AT, 1.5))
                       for i in range(mm.LIVE_PER_SECOND + 5))
        self.assertEqual(answered, mm.LIVE_PER_SECOND)
        self.assertTrue(self.send(live(mm.FRIENDS, friends_body(1999)), A_AT, 2.5))
        # An oversized packet, a bad length and a too-short LIVE_RELAY get nothing.
        self.assertEqual(self.send(live(mm.FRIENDS, friends_body(7)) + bytes(mm.MAX_PACKET), A_AT, 3.0), [])
        self.assertEqual(self.send(live(mm.SEARCH, search_body(7) + b"x"), A_AT, 3.0), [])
        self.assertEqual(self.send(live(mm.LIVE_RELAY, b"\0\0\0\0"), A_AT, 3.0), [])

    def test_one_address_holds_only_so_many_cached_answers(self):
        self.logon()
        for index in range(mm.CACHE_PER_ADDRESS):
            self.send(live(mm.FRIENDS, friends_body(100 + index)), A_AT, 0.0)
        self.assertEqual(len(self.server.cache_keys[A_AT[0]]), mm.CACHE_PER_ADDRESS)
        self.assertEqual(len(self.server.live_cache), mm.CACHE_PER_ADDRESS)
        # Past its cap the address's oldest answer makes room, so a repeat of
        # its newest request is still answered from the cache, not applied twice.
        oldest = next(iter(self.server.cache_keys[A_AT[0]]))
        sessions = len(self.server.sessions)
        self.put(req=1000)
        self.put(req=1000)
        self.assertEqual(len(self.server.sessions), sessions + 1)
        self.assertEqual(len(self.server.live_cache), mm.CACHE_PER_ADDRESS)
        self.assertEqual(len(self.server.cache_keys[A_AT[0]]), mm.CACHE_PER_ADDRESS)
        self.assertNotIn(oldest, self.server.live_cache)
        # A sweep drops the expired answers and their keys. A bad cookie
        # changes nothing, so this request is not cached itself.
        self.send(live(mm.MUTES, mutes_body(1)), B_AT, mm.CACHE_SECONDS + 1.0, cookie=bytes(mm.TOKEN))
        self.assertEqual(self.server.live_cache, {})
        self.assertEqual(self.server.cache_keys, {})

    def test_a_connect_is_never_cached(self):
        self.online()
        self.put(now=0.0)  # A hosts
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        first = dict((to, packet) for packet, to in self.send(live(mm.CONNECT, connect_body(78, ina_a)), B_AT, 0.0))
        self.assertIn(A_AT, first)
        # A logs on from a new port inside B's repeats: the same request id names where A is now.
        moved = (A_AT[0], A_AT[1] + 1)
        self.logon(moved, A, now=1.0)
        again = dict((to, packet) for packet, to in self.send(live(mm.CONNECT, connect_body(78, ina_a)), B_AT, 1.5))
        self.assertIn(moved, again)
        _, public, _, _, _ = mm.LPEER_BODY.unpack_from(again[B_AT], mm.ASKED - mm.TOKEN)
        self.assertEqual(public, mm.endpoint(moved))
        self.assertNotIn((B_AT, nonce(B_AT), struct.pack(">I", 78), mm.CONNECT), self.server.live_cache)

    def test_answer_bytes_are_budgeted_per_address(self):
        self.online()
        stats = tuple((stat_id, 1, stat_id) for stat_id in range(mm.MAX_STATS))
        self.assertEqual(self.done(self.one(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, stats)), A_AT,
                                            0.5, mm.DONE))[1], 0)
        # One STAT_READ naming the same full row 100 times is a small request with a large answer.
        sent = 0
        for _ in range(20):
            sent += sum(len(packet) for packet, _ in self.send(live(mm.STAT_READ, read_body(self.next_request(), 1,
                                                                                          (A,) * 100)), B_AT, 1.0))
        self.assertLessEqual(sent, mm.LIVE_BYTES_PER_SECOND)
        self.assertGreater(sent, 0)
        # The next second has a new budget.
        self.assertTrue(self.send(live(mm.STAT_READ, read_body(self.next_request(), 1, (A,))), B_AT, 2.5))

    def test_a_spent_budget_skips_reads_and_keeps_their_answers_out_of_the_cache(self):
        self.online()
        self.server.answer_bytes[B_AT[0]] = mm.LIVE_BYTES_PER_SECOND
        with mock.patch.object(self.server, "live_request", wraps=self.server.live_request) as request:
            self.assertEqual(self.send(live(mm.STAT_READ, read_body(self.next_request(), 1, (A,))), B_AT, 0.5), [])
            request.assert_not_called()  # spent already: nothing is built to be dropped
        self.assertEqual(self.server.over_cap, 1)
        # A read the budget drops is not cached, so its retry next second is read afresh.
        self.server.answer_bytes[B_AT[0]] = mm.LIVE_BYTES_PER_SECOND - 1
        read = live(mm.STAT_READ, read_body(self.next_request(), 1, (A,)))
        self.assertEqual(self.send(read, B_AT, 0.5), [])
        self.assertEqual(self.server.live_cache, {})
        self.assertTrue(self.send(read, B_AT, 1.5))
        self.assertEqual(len(self.server.live_cache), 1)

    def test_cached_answers_stay_under_their_byte_cap(self):
        self.online()
        stats = tuple((stat_id, 1, stat_id) for stat_id in range(mm.MAX_STATS))
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, stats)), A_AT, 0.0)
        done = self.server.cache_bytes  # the write's DONE
        size = len(self.stats(req=1000, now=0.5)[0][9])
        self.assertEqual(self.server.cache_bytes, done + size)
        with mock.patch.object(mm, "MAX_CACHE_BYTES", 2 * size):
            first = (A_AT, nonce(A_AT), struct.pack(">I", 1000), mm.STAT_READ)
            self.assertIn(first, self.server.live_cache)
            self.stats(B_AT, req=1001, now=0.5)
            self.stats(C_AT, req=1002, now=0.5)
            self.assertNotIn(first, self.server.live_cache)  # the oldest made room
            self.assertNotIn(A_AT[0], self.server.cache_keys)
            self.assertEqual(len(self.server.live_cache), 2)
            self.assertEqual(self.server.cache_bytes, 2 * size)
            self.assertEqual(sum(self.server.cache_sizes.values()), 2 * size)
            # An answer past the whole cap is never kept, and costs no other answer.
            self.assertEqual(len(self.stats(req=1003, now=0.5, xuids=(A, A, A))), 3)
            self.assertEqual(len(self.server.live_cache), 2)
        self.send(live(mm.MUTES, mutes_body(1)), A_AT, mm.CACHE_SECONDS + 1.0)  # a sweep drops them, counts too
        self.assertEqual(list(self.server.cache_sizes), list(self.server.live_cache))
        self.assertEqual(self.server.cache_bytes, sum(self.server.cache_sizes.values()))

    def test_a_full_cache_leaves_no_empty_address_entries(self):
        self.logon()
        self.server.cache_keys = {}
        self.server.live_cache = {("x", i): ([], 1e9) for i in range(mm.MAX_CACHE)}
        self.send(live(mm.FRIENDS, friends_body(500)), A_AT, 0.0)
        self.assertNotIn(A_AT[0], self.server.cache_keys)

    def test_every_player_with_the_default_name_gets_one(self):
        tags = set()
        for index in range(14):
            proof = proof_for(bytes((90 + index,)) * 32)
            sender = (f"192.0.2.{100 + index}", 4000)
            req, hresult, ina, length, tag = self.logon(sender, xuid_for(proof), proof, tag=b"PLAYER", now=1.0)
            self.assertEqual(hresult, 0)
            tags.add(tag[:length].lower())
        self.assertEqual(len(tags), 14)

    def test_an_empty_answer_is_not_cached(self):
        self.online()
        ina_a = struct.unpack(">I", self.server.accounts[A].ina)[0]
        # A hosts nothing yet, so B's CONNECT gets nothing; the same request
        # repeated once A hosts must pair them, not replay the empty answer.
        self.assertEqual(self.send(live(mm.CONNECT, connect_body(77, ina_a)), B_AT, 0.0), [])
        self.put(now=0.5)
        self.assertEqual(len(self.send(live(mm.CONNECT, connect_body(77, ina_a)), B_AT, 1.0)), 2)

    def test_an_answer_replaced_in_the_cache_is_counted_once(self):
        self.logon(now=0.0)  # a logon caches nothing: its nonce keeps its answer
        self.assertTrue(self.send(live(mm.FRIENDS, friends_body(1)), A_AT, 0.0))
        for key, (answers, _) in list(self.server.live_cache.items()):
            self.server.live_cache[key] = (answers, 0.0)  # expired, but no sweep has run yet
        self.assertEqual(len(self.server.cache_keys[A_AT[0]]), 1)
        self.assertTrue(self.send(live(mm.FRIENDS, friends_body(1)), A_AT, 0.5))  # the same request, cached again
        self.assertEqual(len(self.server.cache_keys[A_AT[0]]), 1)

    def test_an_address_registers_only_a_few_accounts_a_minute(self):
        identities = [(xuid_for(proof_for(bytes((10 + index,)) * 32)), proof_for(bytes((10 + index,)) * 32))
                      for index in range(mm.ACCOUNTS_PER_ADDRESS + 1)]
        for index, (xuid, proof) in enumerate(identities[:mm.ACCOUNTS_PER_ADDRESS]):
            self.assertEqual(self.logon(now=1.0, xuid=xuid, proof=proof, tag=b"P%d" % index)[1], 0)
        late_xuid, late_proof = identities[-1]
        self.assertEqual(self.logon(now=1.0, xuid=late_xuid, proof=late_proof, tag=b"LATE")[1], mm.E_FAIL)
        self.assertEqual(self.logon(now=61.0, xuid=late_xuid, proof=late_proof, tag=b"LATE")[1], 0)  # next minute

    def test_an_address_registers_only_so_many_accounts_a_day(self):
        identities = [proof_for(bytes((10 + index,)) * 32) for index in range(mm.ACCOUNTS_PER_DAY + 1)]
        for index, proof in enumerate(identities[:mm.ACCOUNTS_PER_DAY]):
            now = 1.0 + 60.0 * (index // mm.ACCOUNTS_PER_ADDRESS)  # under the per-minute cap, after the first sweep
            self.assertEqual(self.logon(now=now, xuid=xuid_for(proof), proof=proof, tag=b"P%d" % index)[1], 0)
        late = identities[-1]
        self.assertEqual(self.logon(now=3600.0, xuid=xuid_for(late), proof=late, tag=b"LATE")[1], mm.E_FAIL)
        self.assertEqual(self.server.account_days[A_AT[0]], mm.ACCOUNTS_PER_DAY)  # a refusal is not an account
        self.assertEqual(self.logon(now=86400.0, xuid=xuid_for(late), proof=late, tag=b"LATE")[1], 0)  # next day

    def test_a_full_account_table_evicts_a_bare_account_first(self):
        self.fill_accounts()
        old, bare = 1 << 60, 1 << 60 | 1
        for xuid in self.server.accounts:
            self.server.boards_of[xuid] = {2}  # every account has a row but one
        del self.server.boards_of[bare]
        self.server.accounts[old].seen = 0.0  # offline longest, but it has stats
        proof = proof_for(bytes((200,)) * 32)
        self.assertEqual(self.logon(xuid=xuid_for(proof), proof=proof, tag=b"NEW", now=20.0)[1], 0)
        self.assertIn(old, self.server.accounts)
        self.assertNotIn(bare, self.server.accounts)

    def test_a_full_account_table_evicts_the_account_offline_longest(self):
        self.fill_accounts()
        victim, keeper, newest = 1 << 60, 1 << 60 | 1, 1 << 60 | 2
        for xuid in self.server.accounts:
            self.server.boards_of[xuid] = {2}  # all have stats, so age alone picks
        victim_ina = self.server.accounts[victim].ina
        self.server.accounts[victim].seen = 0.0
        self.server.accounts[keeper].seen = 5.0
        self.server.accounts[newest].seen = 15.0
        # References do not save the victim: everything that names it goes too.
        self.server.add_friend(keeper, victim)
        self.server.requests[(victim, newest)] = 0.0
        self.server.invites[(newest, victim)] = mm.Invite(bytes(8), None, 0.0)
        self.server.mutes[keeper] = {victim}
        self.server.mutes[victim] = {keeper}
        self.server.feedback[(victim, 1)] = {keeper}
        self.server.feedback_kinds[victim] = {1}
        self.server.feedback[(keeper, 1)] = {victim, newest}  # a sender drops out, the set stays
        self.server.feedback_kinds[keeper] = {1}
        self.server.feedback[(newest, 2)] = {victim}  # the only sender drops out, so the set goes
        self.server.feedback_kinds[newest] = {2}
        self.server.stats[(1, victim)] = {1: (1, 50)}
        self.server.stats_by_board[1] = {victim, keeper}
        self.server.boards_of[victim] = {1}
        self.server.board_tally(1)  # its cached rank names it
        self.server.live_pairs[mm.pair_key(victim, newest)] = mm.LivePair(0.0, bytes(8))
        self.server.met[frozenset((victim, newest))] = 0.0
        proof = proof_for(bytes((200,)) * 32)
        self.assertEqual(self.logon(xuid=xuid_for(proof), proof=proof, tag=b"NEW", now=20.0)[1], 0)
        self.assertNotIn(victim, self.server.accounts)
        self.assertNotIn(victim_ina, self.server.by_ina)
        self.assertIn(keeper, self.server.accounts)
        self.assertIn(newest, self.server.accounts)
        self.assertNotIn(victim, self.server.friends.get(keeper, set()))
        self.assertNotIn(keeper, self.server.friends.get(victim, set()))
        self.assertNotIn((victim, newest), self.server.requests)
        self.assertNotIn((newest, victim), self.server.invites)
        self.assertNotIn(victim, self.server.mutes.get(keeper, set()))
        self.assertNotIn(victim, self.server.mutes)
        self.assertNotIn(keeper, self.server.mutes)  # its only mute went, and the empty set with it
        self.assertNotIn(keeper, self.server.friends)
        self.assertNotIn((victim, 1), self.server.feedback)
        self.assertNotIn(victim, self.server.feedback_kinds)
        self.assertEqual(self.server.feedback[(keeper, 1)], {newest})
        self.assertNotIn((newest, 2), self.server.feedback)
        self.assertNotIn(newest, self.server.feedback_kinds)
        self.assertNotIn((1, victim), self.server.stats)
        self.assertNotIn(victim, self.server.stats_by_board[1])
        self.assertNotIn(victim, self.server.boards_of)
        self.assertNotIn(1, self.server.rankings)  # rebuilt without the victim
        self.assertEqual(self.server.board_tally(1)[0], [])
        self.assertNotIn(mm.pair_key(victim, newest), self.server.live_pairs)
        self.assertNotIn(frozenset((victim, newest)), self.server.met)

    def test_a_full_account_table_with_everyone_online_refuses_a_new_account(self):
        self.fill_accounts()
        for index, account in enumerate(self.server.accounts.values()):
            account.endpoint = ("192.0.2.5", 20000 + index)
            account.seen = 20.0
        proof = proof_for(bytes((201,)) * 32)
        self.assertEqual(self.logon(xuid=xuid_for(proof), proof=proof, tag=b"NEW", now=20.0)[1], mm.E_FAIL)
        self.assertEqual(len(self.server.accounts), mm.MAX_ACCOUNTS)

    def test_sessions_of_an_offline_host_leave_the_search(self):
        self.online()
        self.put(now=0.0)
        self.assertEqual(self.search(B_AT, now=5.0)[0][3], 1)
        self.assertEqual(self.search(B_AT, now=mm.LIVE_SECONDS + 1.0)[0][3], 0)  # the host went quiet
        self.assertEqual(self.server.sessions, {})

    def test_a_hosts_new_socket_ends_the_sessions_it_left(self):
        self.online()
        kid = self.put(now=0.0)[2]
        self.logon(A_AT, A, now=0.5, state=0x13, kid=kid)  # presence: in that session
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)), A_AT, 1.0)
        self.assertIn((A, B), self.server.invites)
        # A restarted: its new socket heartbeats while the old socket's sessions
        # would otherwise live as long as the account stayed online.
        moved = (A_AT[0], A_AT[1] + 1)
        self.assertEqual(self.logon(moved, A, now=2.0)[1], 0)  # nonce() differs by endpoint
        self.assertEqual(self.server.sessions, {})
        self.assertNotIn((A, B), self.server.invites)
        self.assertEqual(self.put(sender=moved, now=3.0)[1], 0)  # the new process hosts its own
        self.assertEqual(self.search(B_AT, now=3.1)[0][3], 1)

    def test_a_hosts_rebound_port_keeps_its_sessions(self):
        self.online()
        kid = self.put(now=0.0)[2]
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)), A_AT, 1.0)
        # The same process behind a NAT that moved its port: same socket nonce,
        # so its lobby and invite stay.
        moved = (A_AT[0], A_AT[1] + 1)
        same = nonce(A_AT)
        real = nonce
        with mock.patch(f"{__name__}.nonce", lambda sender: same if sender == moved else real(sender)):
            self.assertEqual(self.logon(moved, A, now=2.0)[1], 0)
        self.assertEqual(len(self.server.sessions), 1)
        self.assertIn((A, B), self.server.invites)

    def test_an_invite_goes_when_its_session_ends(self):
        self.online()
        kid = self.put(now=0.0)[2]
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)), A_AT, 1.0)
        self.assertIn((A, B), self.server.invites)
        # The host goes quiet before the invite's own ten minutes: its session
        # ends, and an invite that names it has nothing to join.
        later = mm.LIVE_SECONDS + 2.0
        self.logon(B_AT, B, now=later)  # this packet sweeps
        self.assertEqual(self.server.sessions, {})
        self.assertNotIn((A, B), self.server.invites)

    def test_the_store_round_trips_accounts_friends_invites_mutes_and_stats(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.online()
            kid = self.put(slots=(1, 7, 0, 0))[2]
            self.send(live(mm.FRIEND_OP, friend_op_body(7, 1, A)), B_AT, 0.0)  # B asks A
            self.send(live(mm.FRIEND_OP, friend_op_body(8, 2, B, 1)), A_AT, 0.0)  # A accepts
            self.send(live(mm.FRIEND_OP, friend_op_body(9, 4, B, kid=kid)), A_AT, 1.0)
            self.server.mutes[A] = {C}
            self.send(live(mm.STAT_WRITE, write_body(10, 1, A, ((1, 1, 100), (2, 3, 0)))), A_AT, 1.0)
            self.send(live(mm.STAT_WRITE, write_body(11, 7, A, group_7_stats())), A_AT, 1.0)
            self.assertFalse(os.path.exists(path))  # at most every 30 s
            self.server.maybe_save(1.0)
            self.assertFalse(os.path.exists(path))
            self.server.maybe_save(31.0)
            self.assertTrue(os.path.exists(path))
            self.assertFalse(os.path.exists(path + ".tmp"))
            text = Path(path).read_text(encoding="utf-8")
            stored = json.loads(text)
            self.assertEqual(sorted(stored), ["accounts", "feedback", "friends", "invites", "mutes", "requests",
                                              "server_key", "stats", "version"])
            self.assertEqual([(entry["xuid"], entry["gamertag"]) for entry in stored["accounts"]],
                             [(A, "KASUMI"), (B, "AYANE"), (C, "HAYATE")])
            self.assertNotIn(PROOF.hex(), text)  # only the hash of the proof
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(sorted(reloaded.accounts), sorted([A, B, C]))
            self.assertEqual(reloaded.accounts[A].gamertag, b"KASUMI")
            # Its last logon is kept, in wall clock time: 31 s before the load.
            self.assertAlmostEqual(reloaded.accounts[A].seen, time.monotonic() - 31.0, delta=2.0)
            self.assertTrue(reloaded.are_friends(A, B))
            self.assertEqual(reloaded.invites[(A, B)].kid, kid)
            self.assertEqual(reloaded.mutes[A], {C})
            self.assertEqual(reloaded.stats[(1, A)], {1: (1, 100), 2: (3, 0)})
            self.assertEqual(reloaded.stats[(7, A)],
                             {stat_id: (kind, value) for stat_id, kind, value in group_7_stats()})
            # The reloaded account logs on with its proof and keeps its tag; sessions do not survive.
            req, hresult, ina, length, tag = self.logon(A_AT, A, now=40.0)
            self.assertEqual((hresult, tag[:length]), (0, b"KASUMI"))
            self.assertEqual(reloaded.sessions, {})
            self.assertEqual(self.server.stats[(1, A)], {1: (1, 100), 2: (3, 0)})

    def test_an_account_stored_before_the_challenge_keeps_its_key(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            # As a server from before the challenge wrote it: the hash of the proof it was sent.
            stored = {"version": 1, "accounts": [{"xuid": A, "proof": hashlib.sha256(PROOF).hexdigest(),
                                                  "gamertag": "KASUMI", "title": TITLE}]}
            Path(path).write_text(json.dumps(stored), encoding="utf-8")
            self.server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            # That hash is the key: the account answers its first challenge, and is not registered again.
            self.assertEqual(self.challenge(now=1.0)[1], 1)
            req, hresult, ina, length, tag = self.logon(now=1.0, tag=b"OTHER")
            self.assertEqual((hresult, tag[:length], self.server.registered), (0, b"KASUMI", 0))
            # Nobody claims it with another secret, or with the proof alone.
            self.assertEqual(self.logon(B_AT, A, proof=OTHER_PROOF, now=2.0)[1], mm.E_ACCESSDENIED)
            req, known, nonce = self.challenge(B_AT, A, now=2.0)
            body = self.one(live(mm.LOGON, logon_body(req)), B_AT, 2.0, mm.LOGGED)
            self.assertEqual(mm.LOGGED_BODY.unpack(body)[1], mm.E_ACCESSDENIED)
            self.server.save(3.0)
            self.assertEqual(json.loads(Path(path).read_text(encoding="utf-8"))["accounts"][0]["proof"],
                             stored["accounts"][0]["proof"])

    def test_a_store_from_before_seen_loads_its_accounts_as_seen_now(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.logon(now=1.0)
            self.server.save(2.0)
            stored = json.loads(Path(path).read_text(encoding="utf-8"))
            for entry in stored["accounts"]:
                entry.pop("seen")
            Path(path).write_text(json.dumps(stored), encoding="utf-8")
            before = time.monotonic()
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            after = time.monotonic()
            self.assertGreaterEqual(reloaded.accounts[A].seen, before)
            self.assertLessEqual(reloaded.accounts[A].seen, after)

    def test_a_store_keeps_the_order_its_accounts_were_heard(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            clock, wall = (lambda: 1000.0), (lambda: 1_700_000_000.0)
            self.server = mm.Matchmaker(store=path, random_bytes=self.random, clock=clock, wall=wall)
            self.logon(A_AT, A, now=900.0)
            self.logon(B_AT, B, now=990.0)
            self.server.save(1000.0)
            # Five wall clock minutes pass while nothing runs.
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random, clock=clock,
                                     wall=lambda: 1_700_000_300.0)
            # The times are wall clock ones in the store and the loop clock's on
            # load, so the account heard first is still the one evicted first.
            self.assertLess(reloaded.accounts[A].seen, reloaded.accounts[B].seen)
            self.assertEqual((reloaded.accounts[A].seen, reloaded.accounts[B].seen), (600.0, 690.0))

    def test_a_monotonic_store_seen_is_loaded_as_now(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random,
                                        clock=lambda: 500.0, wall=lambda: 1_700_000_000.0)
            self.logon(now=1.0)
            self.server.save(2.0)
            stored = json.loads(Path(path).read_text(encoding="utf-8"))
            stored["accounts"][0]["seen"] = 12.0  # a store from before the wall clock
            Path(path).write_text(json.dumps(stored), encoding="utf-8")
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random,
                                     clock=lambda: 500.0, wall=lambda: 1_700_000_000.0)
            self.assertEqual(reloaded.accounts[A].seen, 500.0)

    def test_a_loaded_store_indexes_its_stats(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.online()
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A, ((1, 1, 100),))), A_AT, 0.0)
            self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, B, ((1, 1, 300),))), B_AT, 0.0)
            self.server.save(1.0)
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(reloaded.stats_by_board, {1: {A, B}})
            self.assertEqual(reloaded.boards_of, {A: {1}, B: {1}})
            self.assertEqual(reloaded.board_tally(1)[0], [(1, B), (2, A)])  # only the board's rows were read

    def test_a_store_keeps_pending_requests_and_invites_with_their_ages(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            clock = lambda: 1000.0
            self.server = mm.Matchmaker(store=path, random_bytes=self.random, clock=clock,
                                        wall=lambda: 1_700_000_000.0)
            self.logon(A_AT, A, now=900.0)
            self.logon(B_AT, B, now=900.0)
            kid = self.put(now=900.0)[2]
            self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 1, B)), A_AT, 900.0)
            self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, B, kid=kid)), A_AT, 900.0)
            self.server.save(1000.0)
            # Both were made 400 s before the load, which is inside their lives.
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random, clock=clock,
                                     wall=lambda: 1_700_000_300.0)
            self.assertEqual(reloaded.requests[(A, B)], 600.0)
            self.assertEqual(reloaded.invites[(A, B)].seen, 600.0)
            self.assertEqual(reloaded.invites[(A, B)].kid, kid)

    def test_a_malformed_store_entry_is_skipped_with_one_log_line(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            data = {"version": 1, "accounts": [], "friends": [[A, B], [A], "x", 5, [A, B, C]],
                    "requests": [[A, B], ["bad"]], "invites": [], "mutes": [[A, B], 5],
                    "stats": [{"board": 1, "xuid": A, "stats": [[1, 1, 2], ["bad"]]},
                              {"board": 2, "xuid": A, "stats": [[1, 1, 2]]}]}
            Path(path).write_text(json.dumps(data), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertTrue(server.are_friends(A, B))
            self.assertIn((A, B), server.requests)
            self.assertEqual(server.mutes[A], {B})
            self.assertNotIn((1, A), server.stats)
            self.assertEqual(server.stats[(2, A)], {1: (1, 2)})
            self.assertIn("skipped 7 malformed entries", errors.getvalue())
            self.assertEqual(len(errors.getvalue().splitlines()), 1)

    def test_a_store_number_too_large_for_float_is_skipped(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            huge = int("9" * 400)  # float() of it raises OverflowError, not ValueError
            data = {"version": 1, "accounts": [], "friends": [], "requests": [[A, B, huge]],
                    "invites": [{"kid": NO_KID.hex(), "from": A, "to": B, "answer": "", "seen": huge}],
                    "mutes": [], "stats": []}
            Path(path).write_text(json.dumps(data), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.assertNotIn((A, B), server.requests)
            self.assertEqual(server.invites, {})
            self.assertIn("skipped 2 malformed entries", errors.getvalue())
            self.assertEqual(len(errors.getvalue().splitlines()), 1)

    def test_stored_stats_the_wire_cannot_carry_are_skipped(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            rows = [{"board": 1, "xuid": A, "stats": [[70000, 2, 1]]},   # stat id past 16 bits
                    {"board": 1, "xuid": A, "stats": [[1, 300, 1]]},     # type past 8 bits
                    {"board": 1, "xuid": A, "stats": [[1, 2, 2 ** 70]]},  # value past 64 bits
                    {"board": 1, "xuid": A, "stats": [[1, 4, 1]]},       # kind live_stat_write refuses
                    {"board": 2 ** 32, "xuid": A, "stats": [[1, 2, 1]]},
                    {"board": 1, "xuid": 2 ** 64, "stats": [[1, 2, 1]]},
                    {"board": 3, "xuid": B, "stats": [[1, 2, -5]]}]      # in range: kept
            data = {"version": 1, "accounts": [], "friends": [], "requests": [], "invites": [],
                    "mutes": [], "stats": rows}
            Path(path).write_text(json.dumps(data), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.assertEqual(server.stats, {(3, B): {1: (2, -5)}})
            self.assertIn("skipped 6 malformed entries", errors.getvalue())

    def test_stored_xuids_and_titles_the_wire_cannot_carry_are_skipped(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            proof = (b"p" * 32).hex()
            data = {"version": 1,
                    "accounts": [{"xuid": A, "proof": proof, "gamertag": "AAA", "title": 2 ** 32},
                                 {"xuid": 2 ** 64, "proof": proof, "gamertag": "BIG", "title": 1}],
                    "friends": [[A, 2 ** 64], [A, -1]], "requests": [[A, 2 ** 64, 1]],
                    "invites": [{"kid": NO_KID.hex(), "from": A, "to": -1, "answer": ""}],
                    "mutes": [[A, 2 ** 64]], "stats": []}
            Path(path).write_text(json.dumps(data), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.assertEqual((server.accounts, server.requests, server.invites, server.mutes), ({}, {}, {}, {}))
            self.assertEqual(list(server.related(A)), [])
            self.assertIn("skipped 7 malformed entries", errors.getvalue())

    def test_a_failed_store_write_keeps_the_last_file_and_removes_its_temp(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.logon(now=1.0)
            self.server.save(2.0)
            good = Path(path).read_bytes()
            self.server.dirty = True  # something new to write
            errors = io.StringIO()
            with mock.patch.object(mm.os, "replace", side_effect=OSError("no space")), \
                    contextlib.redirect_stderr(errors):
                self.server.save(3.0)
            self.assertIn(f"matchmaker: cannot write {path}", errors.getvalue())
            self.assertEqual(Path(path).read_bytes(), good)  # the last good file
            self.assertEqual(os.listdir(folder), ["live.json"])  # and no temporary file beside it
            self.assertTrue(self.server.dirty)  # the next save tries again

    def test_a_store_save_is_taken_off_the_packet_path(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random, inline_save=False)
            self.logon(now=1.0)
            self.logon(now=100.0)  # long past STORE_SECONDS, and still no write on the packet's thread
            self.assertFalse(os.path.exists(path))
            self.assertTrue(self.server.dirty)
            asyncio.run(mm.save_store(self.server, asyncio.Lock(), 100.0))
            self.assertEqual(json.loads(Path(path).read_text(encoding="utf-8"))["accounts"][0]["xuid"], A)
            self.assertEqual((self.server.dirty, self.server.stored), (False, 100.0))
            # A failed write keeps the change to try again.
            self.server.dirty = True
            errors = io.StringIO()
            with mock.patch.object(mm.os, "replace", side_effect=OSError("no space")), \
                    contextlib.redirect_stderr(errors):
                asyncio.run(mm.save_store(self.server, asyncio.Lock(), 200.0))
            self.assertIn(f"matchmaker: cannot write {path}", errors.getvalue())
            self.assertEqual((self.server.dirty, self.server.stored), (True, 100.0))
            self.assertEqual(os.listdir(folder), ["live.json"])

    def test_a_store_write_does_not_write_through_a_stale_temp_path(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            os.mkdir(path + ".tmp")  # a leftover, or a trap, at the name an older save used
            self.server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.logon(now=1.0)
            self.server.save(2.0)
            self.assertEqual(json.loads(Path(path).read_text(encoding="utf-8"))["accounts"][0]["xuid"], A)
            self.assertTrue(os.path.isdir(path + ".tmp"))
            self.assertEqual(sorted(os.listdir(folder)), ["live.json", "live.json.tmp"])

    @unittest.skipUnless(os.name == "posix", "POSIX file modes")
    def test_the_store_is_written_owner_only(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.logon(now=1.0)
            self.server.save(2.0)
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            # A store made wider by an older server or by hand is narrowed by the next save.
            os.chmod(path, 0o644)
            self.server.dirty = True
            self.server.save(3.0)
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)

    def test_without_a_store_nothing_is_written(self):
        with tempfile.TemporaryDirectory() as folder:
            self.server = mm.Matchmaker(store=None, random_bytes=self.random)
            self.logon()
            self.server.save(1.0)
            self.assertEqual(os.listdir(folder), [])
            self.assertIsNone(self.server.store)
            self.assertEqual(self.server.document()["accounts"][0]["xuid"], A)

    def test_live_status_holds_only_counts(self):
        self.online()
        self.put(now=0.0)
        self.send(live(mm.SEARCH, search_body(self.next_request(), 0, b"")), A_AT, 0.0, cookie=bytes(mm.TOKEN))
        line = self.server.live_status(1.0)
        self.assertEqual(line, "live: accounts 3, online 3, sessions 1, spectators 0, connects 0, pushes 0, friends 0, "
                               "requests 0, invites 0, mutes 0, stats 0, feedback 0, pairs 0, cache 1 (0 KiB), "
                               "relayed 0 (0 KiB), over the cap 0, bad cookies 1")
        self.assertTrue(self.server.live_status(2.0).endswith("bad cookies 0"))  # counted since the line before
        for secret in ("KASUMI", "AYANE", "HAYATE", A_AT[0], B_AT[0], str(A)):
            self.assertNotIn(secret, line)

    def test_a_removed_room_kind_gets_no_answer(self):
        # 1 to 8 and 11 were the Versus room protocol. They are gone, and the
        # numbers of the kinds that remain, 9 RELAY and 10 COOKIE, are unchanged.
        self.assertEqual((mm.RELAY, mm.COOKIE, mm.LOGON, mm.LIVE_RELAY), (9, 10, 12, 34))
        for kind in (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11):
            self.assertEqual(self.send(mm.header(kind) + NO_TOKENS, A_AT, 0.0), [])

    def stored_state(self):
        """A server holding a row of every kind the store keeps."""
        self.server = mm.Matchmaker(random_bytes=self.random, clock=lambda: 1000.0, wall=lambda: 1_700_000_000.5)
        self.online(now=900.25)
        self.server.add_friend(A, B)
        self.server.add_friend(C, A)
        self.server.requests.update({(B, C): 950.0, (A, C): 940.0})
        self.server.invites.update({(B, A): mm.Invite(b"k" * 8, "", 960.0),
                                    (A, B): mm.Invite(NO_KID, "\u00e9\ufffd yes", 930.0)})
        self.server.mutes.update({A: {C, B}, C: {A}})
        self.server.feedback.update({(B, 2): {C, A}, (B, 1): {A}, (A, 4): {B}})
        self.server.stats.update({(7, A): {stat_id: (kind, value) for stat_id, kind, value in group_7_stats()},
                                  (1, B): {2: (2, -(1 << 63)), 1: (1, 100)}, (1, A): {1: (3, 5)}})

    def test_a_snapshot_writes_the_bytes_the_document_does(self):
        self.stored_state()
        expected = (json.dumps(self.server.document(1000.0), sort_keys=True, separators=(",", ":")) + "\n").encode()
        with tempfile.TemporaryDirectory() as folder, mock.patch.object(mm.matchmaker_store, "ROWS_PER_WRITE", 2):
            snapshot, document = os.path.join(folder, "snapshot.json"), os.path.join(folder, "document.json")
            self.assertTrue(mm.matchmaker_store.write_snapshot(
                snapshot, mm.matchmaker_store.snapshot_state(self.server, 1000.0)))
            self.assertTrue(mm.write_document(document, self.server.document(1000.0)))
            self.assertEqual(Path(snapshot).read_bytes(), expected)
            self.assertEqual(Path(document).read_bytes(), expected)

    def test_a_snapshot_keeps_the_state_it_was_taken_with(self):
        self.stored_state()
        before = self.server.document(1000.0)
        snapshot = mm.matchmaker_store.snapshot_state(self.server, 1000.0)
        # What the event loop changes while the thread writes.
        self.server.add_friend(B, C)
        self.server.feedback[(B, 1)].add(C)
        self.server.mutes[C].add(B)
        self.server.stats[(1, A)][2] = (2, 7)
        self.server.invites[(A, B)].seen = 999.0
        self.server.accounts[A].seen = 999.0
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            mm.matchmaker_store.write_snapshot(path, snapshot)
            self.assertEqual(json.loads(Path(path).read_text(encoding="utf-8")), before)

    def test_a_loaded_store_holds_requests_and_invites_oldest_first(self):
        self.stored_state()
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            mm.write_document(path, self.server.document(1000.0))  # sorted by XUIDs, not by age
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random, clock=lambda: 1000.0,
                                     wall=lambda: 1_700_000_000.5)
            self.assertEqual(list(reloaded.requests), [(A, C), (B, C)])
            self.assertEqual(list(reloaded.invites), [(A, B), (B, A)])
            self.assertEqual(set(reloaded.requests.naming(C)), {(A, C), (B, C)})
            self.assertEqual(set(reloaded.invites.naming(A)), {(A, B), (B, A)})

    def test_stored_numbers_at_the_wire_limits_load_and_past_them_are_skipped(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            proof = (b"p" * 32).hex()
            top = 2 ** 64 - 1
            data = {"version": 1,
                    "accounts": [{"xuid": top, "proof": proof, "gamertag": "TOP", "title": 2 ** 32 - 1},
                                 {"xuid": A, "proof": proof, "gamertag": "NEG", "title": -1},
                                 {"xuid": "x", "proof": proof, "gamertag": "STR", "title": 1}],
                    "friends": [[A, top], [A, 1.5], [A, float("inf")]],
                    "stats": [{"board": 2 ** 32 - 1, "xuid": top,
                               "stats": [[0xFFFF, 2, 2 ** 63 - 1], [0, 1, -(2 ** 63)]]},
                              {"board": 1, "xuid": A, "stats": [[1, 2, 2 ** 63]]},
                              {"board": 1, "xuid": A, "stats": [[-1, 2, 1]]},
                              {"board": -1, "xuid": A, "stats": [[1, 2, 1]]},
                              {"board": 1, "xuid": A, "stats": [[1, 0, 1]]}]}
            Path(path).write_text(json.dumps(data), encoding="utf-8")
            errors = io.StringIO()
            with contextlib.redirect_stderr(errors):
                server = mm.Matchmaker(lambda: 1, store=path, random_bytes=self.random)
            self.assertEqual(list(server.accounts), [top])
            self.assertEqual(server.accounts[top].title, 2 ** 32 - 1)
            self.assertTrue(server.are_friends(A, top))
            self.assertTrue(server.are_friends(A, 1))  # int() of a float, as before
            self.assertEqual(server.stats, {(2 ** 32 - 1, top): {0xFFFF: (2, 2 ** 63 - 1), 0: (1, -(2 ** 63))}})
            self.assertIn("skipped 7 malformed entries", errors.getvalue())

    def test_a_heartbeat_does_not_check_a_settled_name_again(self):
        self.logon(tag=b"KASUMI")
        self.assertFalse(self.server.accounts[A].tag_replaceable)
        fallback = mock.Mock(wraps=mm.FALLBACK_TAG)
        with mock.patch.object(mm, "printable", side_effect=AssertionError("printable")), \
                mock.patch.object(mm, "name_banned", side_effect=AssertionError("name_banned")), \
                mock.patch.object(mm, "FALLBACK_TAG", fallback):
            self.assertEqual(self.logon(tag=b"AYANE", now=5.0)[1:2], (0,))
        fallback.fullmatch.assert_not_called()
        self.assertEqual(self.server.accounts[A].gamertag, b"KASUMI")
        # A fallback name is still replaceable, and is not once replaced.
        self.logon(B_AT, B, tag=b"")
        self.assertTrue(self.server.accounts[B].tag_replaceable)
        self.assertEqual(self.logon(B_AT, B, tag=b"AYANE", now=1.0)[4][:5], b"AYANE")
        self.assertFalse(self.server.accounts[B].tag_replaceable)

    def test_a_minute_rollover_reuses_the_last_cookie_as_the_previous_one(self):
        self.logon()
        account = self.server.accounts[A]
        old = self.server.cookie(A_AT, 0)
        self.server.check_cookie(A_AT, old, nonce(A_AT), 59.0, account)
        with mock.patch.object(self.server, "cookie", wraps=self.server.cookie) as cookie:
            # The old cookie in the next minute: only the new one is hashed.
            refresh, refused = self.server.check_cookie(A_AT, old, nonce(A_AT), 61.0, account)
            self.assertIsNone(refused)
            self.assertEqual(refresh, [(mm.COOKIE_HEAD + nonce(A_AT) + self.server.cookie(A_AT, 1), A_AT)])
            self.assertEqual(cookie.call_count, 2)  # one by check_cookie, one by this test
            self.assertEqual(account.cookie_cache[0], 1)
            cookie.reset_mock()
            self.server.check_cookie(A_AT, old, nonce(A_AT), 62.0, account)
            cookie.assert_not_called()
            # Another endpoint hashes both, once, then keeps them.
            self.server.check_cookie(B_AT, old, nonce(B_AT), 62.0, account)
            self.server.check_cookie(B_AT, old, nonce(B_AT), 62.0, account)
            self.assertEqual(cookie.call_count, 2)
            # A cookie two minutes old is refused.
            self.assertIsNone(self.server.check_cookie(A_AT, old, nonce(A_AT), 121.0, account)[0])

    def test_a_pair_counts_each_side_per_second(self):
        pair = mm.LivePair(0.0, bytes(8))
        self.assertEqual([pair.tick(A, 0.1), pair.tick(B, 0.2), pair.tick(A, 0.9), pair.tick(B, 0.95)],
                         [1, 1, 2, 2])
        self.assertEqual([pair.tick(B, 1.0), pair.tick(A, 1.5), pair.tick(B, 1.9)], [1, 1, 2])

    def test_live_pairs_count_their_openers_however_they_change(self):
        pairs = self.server.live_pairs
        pairs[(1, 2)] = mm.LivePair(0.0, bytes(8), "192.0.2.1")
        pairs[(1, 3)] = mm.LivePair(0.0, bytes(8), "192.0.2.1")
        pairs[(2, 3)] = mm.LivePair(0.0, bytes(8))
        self.assertEqual(self.server.live_pairs_at("192.0.2.1"), 2)
        pairs[(1, 2)] = mm.LivePair(0.0, bytes(8), "192.0.2.2")  # a replaced pair counts for its new opener
        self.assertEqual((self.server.live_pairs_at("192.0.2.1"), self.server.live_pairs_at("192.0.2.2")), (1, 1))
        del pairs[(1, 3)]
        self.assertIsNotNone(pairs.pop((1, 2)))
        self.assertIsNone(pairs.pop((1, 2)))
        self.assertEqual(pairs.by_opener, {})
        pairs[(1, 2)] = mm.LivePair(0.0, bytes(8), "192.0.2.1")
        pairs.clear()
        self.assertEqual(self.server.live_pairs_at("192.0.2.1"), 0)

    def test_virtual_addresses_skip_a_zero_host_part_and_wrap(self):
        self.assertEqual(self.server.next_ina(), bytes((10, 1, 0, 1)))
        self.server.ina_next = 0x0100fe
        self.assertEqual([self.server.next_ina() for _ in range(2)], [bytes((10, 1, 0, 255)), bytes((10, 1, 1, 1))])
        self.server.ina_next = 0xfefffe
        self.server.by_ina[bytes((10, 1, 0, 1))] = None  # taken
        self.assertEqual([self.server.next_ina() for _ in range(2)], [bytes((10, 254, 255, 255)), bytes((10, 1, 0, 2))])

    def test_requests_invites_and_meetings_stay_oldest_first_so_sweep_stops_early(self):
        self.server.requests[(A, B)] = 0.0
        self.server.requests[(B, C)] = 1.0
        self.server.requests[(A, B)] = 2.0  # asked again: now the newest
        self.assertEqual(list(self.server.requests), [(B, C), (A, B)])
        self.assertEqual(self.server.requests.naming(A), [(A, B)])
        self.server.invites[(A, B)] = mm.Invite(NO_KID, None, 0.0)
        self.server.invites[(B, C)] = mm.Invite(NO_KID, None, 1.0)
        self.server.invites[(A, B)] = mm.Invite(NO_KID, None, 2.0)
        self.server.met[frozenset((A, B))] = 0.0
        self.server.met[frozenset((B, C))] = 1.0
        self.server.sweep(mm.REQUEST_SECONDS + 1.5)
        self.assertEqual(list(self.server.requests), [(A, B)])
        self.assertEqual(list(self.server.invites), [])
        self.assertEqual(self.server.met, {})
        # Answering an invite makes it the newest seen.
        self.online(now=10.0)
        kid = self.put(sender=B_AT, now=10.0)[2]
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 4, A, kid=kid)), B_AT, 10.0)
        self.server.invites[(C, A)] = mm.Invite(NO_KID, None, 11.0)
        self.send(live(mm.FRIEND_OP, friend_op_body(self.next_request(), 6, B, 1, kid)), A_AT, 12.0)
        self.assertEqual(list(self.server.invites), [(C, A), (B, A)])

    def test_a_store_loads_requests_and_invites_oldest_first(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            wall = 1_700_000_000.0
            with open(path, "w", encoding="utf-8") as store:
                json.dump({"version": mm.STORE_VERSION, "accounts": [],
                           "requests": [[A, B, wall - 10], [A, C, wall - 30], [B, C, wall - 20]],
                           "invites": [{"kid": NO_KID.hex(), "from": A, "to": B, "answer": None, "seen": wall - 10},
                                       {"kid": NO_KID.hex(), "from": B, "to": C, "answer": None, "seen": wall - 30}]},
                          store)
            reloaded = mm.Matchmaker(store=path, clock=lambda: 1000.0, wall=lambda: wall)
            self.assertEqual(list(reloaded.requests), [(A, C), (B, C), (A, B)])
            self.assertEqual(list(reloaded.invites), [(B, C), (A, B)])

    def test_a_search_result_row_follows_an_update_and_a_new_gamertag(self):
        self.online()
        kid = self.put(sender=A_AT, now=0.0, slots=(1, 7, 0, 0), attrs=b"\x01")[2]
        self.assertEqual(self.search(B_AT, now=0.5)[0][4][5:], (1, 7, 0, 0, 1))
        self.put(sender=A_AT, now=1.0, kid=kid, slots=(2, 6, 0, 0), attrs=b"\x02\x03")
        row = self.search(B_AT, now=1.5)[0]
        self.assertEqual(row[4][5:], (2, 6, 0, 0, 2))
        self.server.set_gamertag(self.server.accounts[A], b"LEIFANG")
        self.assertEqual(self.search(B_AT, now=2.0)[0][4][3].rstrip(b"\0"), b"LEIFANG")

    def test_a_search_keeps_sessions_born_together_in_the_order_they_were_made(self):
        self.online()
        first = self.put(sender=A_AT, now=1.0)[2]
        second = self.put(sender=C_AT, now=1.0)[2]
        third = self.put(sender=C_AT, now=2.0)[2]
        self.assertEqual([row[4][0] for row in self.search(B_AT, now=3.0)], [third, first, second])

    def test_an_ed25519_logon_registers_with_the_public_key_alone(self):
        self.server = mm.Matchmaker(random_bytes=self.random, server_key=SERVER_SEED)
        req, status, xuid, nonce, server, signature = self.ed_challenge(now=0.0)
        self.assertEqual((status, xuid, server), (0, ED_A, ed25519.public_key(SERVER_SEED)))
        signed = mm.ED_NONCE_LABEL + nonce + mm.ED_NONCE_SIGNED.pack(req, ED_A, 0)
        self.assertTrue(ed25519.verify(server, signed, signature))
        body = self.one(live(mm.ED_LOGON, ed_logon_body(req, nonce=nonce)), A_AT, 0.0, mm.LOGGED)
        _, hresult, ina, length, tag = mm.LOGGED_BODY.unpack(body)
        self.assertEqual((hresult, tag[:length]), (0, b"KASUMI"))
        account = self.server.accounts[ED_A]
        self.assertEqual((account.auth, account.key, account.ina), ("ed25519", ED_PUBLIC, struct.pack(">I", ina)))
        # The next logon finds the account, and the store keeps its public key and nothing secret.
        self.assertEqual(self.ed_challenge(now=1.0)[1], 1)
        self.assertEqual(self.ed_logon(now=2.0)[1], 0)
        row = self.server.document()["accounts"][0]
        self.assertEqual((row["xuid"], row["auth"], row["pubkey"]), (ED_A, "ed25519", ED_PUBLIC.hex()))
        self.assertNotIn("proof", row)
        self.assertNotIn(ED_SEED.hex(), json.dumps(self.server.document()))

    def test_an_ed25519_logon_is_refused_without_the_key(self):
        req, _, _, nonce, _, _ = self.ed_challenge(now=0.0)
        forged = ed_logon_body(req, ED_OTHER_SEED, nonce, public=ED_PUBLIC)  # another key signed it
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, forged), A_AT, 0.0, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        self.assertNotIn(ED_A, self.server.accounts)
        # A challenge is answered once: the right signature after a refusal is refused too.
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, ed_logon_body(req, nonce=nonce)), A_AT,
                                                        0.0, mm.LOGGED))[1], mm.E_ACCESSDENIED)
        # The XUID must be the key's.
        req, _, _, nonce, _, _ = self.ed_challenge(xuid=A, now=0.1)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, ed_logon_body(req, nonce=nonce, xuid=A)),
                                                        A_AT, 0.1, mm.LOGGED))[1], mm.E_ACCESSDENIED)
        # A field changed after signing.
        req, _, _, nonce, _, _ = self.ed_challenge(now=0.2)
        body = bytearray(ed_logon_body(req, nonce=nonce))
        body[-16] = 3  # the tag length
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, bytes(body)), A_AT, 0.2, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        # A good logon, then a capture of it against a new challenge.
        req, _, _, nonce, _, _ = self.ed_challenge(now=0.3)
        captured = live(mm.ED_LOGON, ed_logon_body(req, nonce=nonce))
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(captured, A_AT, 0.3, mm.LOGGED))[1], 0)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(captured, A_AT, 0.4, mm.LOGGED))[1], 0)  # said again
        self.ed_challenge(now=0.5, req=req + 100)
        replay = captured[:mm.ASKED] + struct.pack(">I", req + 100) + captured[mm.ASKED + 4:]
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(replay, A_AT, 0.5, mm.LOGGED))[1], mm.E_ACCESSDENIED)
        # No challenge at all.
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, ed_logon_body(999)), B_AT, 0.6,
                                                        mm.LOGGED))[1], mm.E_ACCESSDENIED)

    def test_the_two_account_kinds_never_answer_for_each_other(self):
        # An Ed25519 account's key is public, so an HMAC keyed by it logs nothing on.
        self.assertEqual(self.ed_logon(now=0.0)[1], 0)
        req, known, nonce = self.challenge(B_AT, ED_A, 1.0)
        self.assertEqual(known, 1)
        body = mm.LOGON_BODY.pack(req, ED_A, bytes(32), BUILD, TITLE, 0, NO_KID, 1, b"X".ljust(15, b"\0"))
        body = body[:mm.LOGON_ANSWER.start] + mm.logon_answer(ED_PUBLIC, nonce, body) + body[mm.LOGON_ANSWER.stop:]
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.LOGON, body), B_AT, 1.0, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        # Even if an HMAC account already holds the same XUID (a 48-bit hash collision or store
        # entry), an Ed25519 logon for that XUID is refused.
        hmac_at_ed_b = mm.Account(ED_B, hashlib.sha256(OTHER_PROOF).digest(), b"AYANE", TITLE)
        hmac_at_ed_b.ina = self.server.next_ina()
        self.server.add_account(hmac_at_ed_b)
        self.assertEqual(self.server.accounts[ED_B].auth, "hmac")
        req, _, _, nonce, _, _ = self.ed_challenge(C_AT, ED_B, 3.0)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, ed_logon_body(req, ED_OTHER_SEED, nonce)),
                                                        C_AT, 3.0, mm.LOGGED))[1], mm.E_ACCESSDENIED)

    def test_a_heartbeat_keeps_an_account_online_from_its_own_socket(self):
        self.assertEqual(self.ed_logon(now=0.0)[1], 0)
        account = self.server.accounts[ED_A]
        kid = self.put(sender=A_AT, now=1.0)[2]
        _, hresult, ina, length, tag = self.heartbeat(now=5.0, state=mm.PRESENCE_SESSION, kid=kid, req=50)
        self.assertEqual((hresult, struct.pack(">I", ina), tag[:length]), (0, account.ina, b"KASUMI"))
        self.assertEqual((account.seen, account.state, account.kid), (5.0, mm.PRESENCE_SESSION, kid))
        # Only the socket that logged the account on, with its nonce, for its own XUID.
        self.assertEqual(self.heartbeat(B_AT, now=6.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.heartbeat(xuid=A, now=6.0)[1], mm.E_ACCESSDENIED)
        packet = mm.header(mm.HEARTBEAT) + b"another!" + self.server.cookie(A_AT, 0) + \
            mm.HEARTBEAT_BODY.pack(51, ED_A, 0, NO_KID)
        answers = self.server.handle(packet, A_AT, 6.0)
        self.assertEqual(mm.LOGGED_BODY.unpack_from(answers[0][0], mm.ASKED - mm.TOKEN)[1], mm.E_ACCESSDENIED)
        self.assertEqual(account.seen, 5.0)
        # A heartbeat is not a cached answer: the same request after the account went offline is refused.
        self.assertEqual(self.heartbeat(now=5.0 + mm.LIVE_SECONDS + 1.0, req=50)[1], mm.E_ACCESSDENIED)
        # A fresh logon from the same socket brings it back.
        self.assertEqual(self.ed_logon(now=30.0)[1], 0)
        self.assertEqual(self.heartbeat(now=31.0)[1], 0)

    def test_ed25519_work_is_capped_per_address(self):
        with mock.patch.object(mm, "ED_PER_SECOND", 2):
            self.ed_challenge(now=0.0)
            self.ed_challenge(now=0.0)
            self.assertEqual(self.send(live(mm.ED_CHALLENGE, ed_challenge_body(self.next_request(), ED_A)), A_AT, 0.0),
                             [])
            self.assertEqual(self.ed_challenge(B_AT, ED_B, now=0.0)[1], 0)  # another address has its own
            self.assertEqual(self.ed_logon(now=1.5)[1], 0)  # a sweep later

    def test_the_server_key_and_ed25519_accounts_survive_a_restart(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertTrue(self.server.dirty)  # a new key is written with the first save
            self.assertEqual(self.ed_logon(now=0.0)[1], 0)
            self.assertEqual(self.logon(B_AT, B, now=0.0)[1], 0)
            self.server.save(1.0)
            stored = json.loads(Path(path).read_text(encoding="utf-8"))
            self.assertEqual(stored["server_key"], self.server.server_seed.hex())
            rows = {row["xuid"]: row for row in stored["accounts"]}
            self.assertEqual((rows[ED_A]["auth"], rows[ED_A]["pubkey"]), ("ed25519", ED_PUBLIC.hex()))
            self.assertNotIn("auth", rows[B])
            reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertEqual(reloaded.server_public, self.server.server_public)
            self.assertFalse(reloaded.dirty)
            self.assertEqual((reloaded.accounts[ED_A].auth, reloaded.accounts[ED_A].key), ("ed25519", ED_PUBLIC))
            self.assertEqual(reloaded.accounts[B].auth, "hmac")
            # The restarted server does not know the socket: the heartbeat is told to log on again, and does.
            self.server = reloaded
            self.assertEqual(self.heartbeat(now=2.0)[1], mm.E_ACCESSDENIED)
            req, status, xuid, _, server, _ = self.ed_challenge(now=2.0)
            self.assertEqual((status, xuid, server), (1, ED_A, ed25519.public_key(self.server.server_seed)))
            self.assertEqual(self.ed_logon(now=2.0)[1], 0)
            self.assertEqual(self.heartbeat(now=3.0)[1], 0)
            # A key given to the server is the one it signs with, whatever the store holds.
            given = mm.Matchmaker(store=path, random_bytes=self.random, server_key=SERVER_SEED)
            self.assertEqual(given.server_public, ed25519.public_key(SERVER_SEED))
            self.assertTrue(given.dirty)

    def test_hmac_account_upgrades_in_place_to_ed25519_keeping_friends_and_stats(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            self.server = mm.Matchmaker(store=path, random_bytes=self.random, server_key=SERVER_SEED)
            # Existing HMAC player A with a friend, mute, and leaderboard stat.
            _, hresult, ina_before, _, _ = self.logon(A_AT, A, tag=b"KASUMI", now=0.0)
            self.assertEqual(hresult, 0)
            self.assertEqual(self.logon(B_AT, B, tag=b"AYANE", now=0.0)[1], 0)
            self.server.add_friend(A, B)
            self.server.mutes[A] = {C}
            self.server.stats[(1, A)] = {1: (1, 42)}
            self.server.stats_by_board[1] = {A}
            self.server.boards_of[A] = {1}
            # Upgraded client sends ED_CHALLENGE naming both ED_A and legacy A -> gets status 2 for A.
            req, status, xuid, nonce, server_pub, sig = self.ed_challenge(A_AT, ED_A, now=1.0, legacy=A)
            self.assertEqual((status, xuid, server_pub), (mm.ED_STATUS_UPGRADE, A, ed25519.public_key(SERVER_SEED)))
            self.assertTrue(ed25519.verify(server_pub, mm.ED_NONCE_LABEL + nonce +
                                           mm.ED_NONCE_SIGNED.pack(req, A, mm.ED_STATUS_UPGRADE), sig))
            # Plain ED_LOGON cannot bypass ED_UPGRADE on a status-2 challenge.
            self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, ed_logon_body(req, ED_SEED, nonce, xuid=A)),
                                                            A_AT, 1.0, mm.LOGGED))[1], mm.E_ACCESSDENIED)
            # Fresh challenge -> real ED_UPGRADE converts the account in place.
            req, status, xuid, nonce, server_pub, _ = self.ed_challenge(A_AT, ED_A, now=1.1, legacy=A)
            self.assertEqual((status, xuid), (mm.ED_STATUS_UPGRADE, A))
            upgrade = live(mm.ED_UPGRADE, ed_upgrade_body(req, A, PROOF, ED_SEED, nonce, server_pub))
            _, hresult, ina_after, length, tag = mm.LOGGED_BODY.unpack(self.one(upgrade, A_AT, 1.1, mm.LOGGED))
            self.assertEqual((hresult, ina_after, tag[:length]), (0, ina_before, b"KASUMI"))
            # Resending ED_UPGRADE (lost LOGGED) gets the cached OK answer even though auth is now ed25519.
            self.assertEqual(mm.LOGGED_BODY.unpack(self.one(upgrade, A_AT, 1.2, mm.LOGGED))[1], 0)
            self.assertEqual((self.server.accounts[A].auth, self.server.accounts[A].key), ("ed25519", ED_PUBLIC))
            self.assertNotIn(ED_A, self.server.accounts)
            self.assertEqual(self.server.friends[A], {B})
            self.assertEqual(self.server.mutes[A], {C})
            self.assertEqual(self.server.stats[(1, A)], {1: (1, 42)})
            # Fast HEARTBEAT works under legacy XUID A, and old HMAC logon is now refused (no downgrade).
            self.assertEqual(self.heartbeat(A_AT, xuid=A, now=2.0)[1], 0)
            self.assertEqual(self.logon(A_AT, A, now=2.5)[1], mm.E_ACCESSDENIED)
            # Store saves only pubkey (HMAC key is gone), and after restart ED_CHALLENGE returns status 1 for A.
            self.server.save(3.0)
            stored = json.loads(Path(path).read_text(encoding="utf-8"))
            rows = {row["xuid"]: row for row in stored["accounts"]}
            self.assertEqual((rows[A]["auth"], rows[A]["pubkey"]), ("ed25519", ED_PUBLIC.hex()))
            self.assertNotIn("proof", rows[A])
            self.server = mm.Matchmaker(store=path, random_bytes=self.random)
            req, status, xuid, nonce, _, _ = self.ed_challenge(A_AT, ED_A, now=4.0, legacy=A)
            self.assertEqual((status, xuid), (mm.ED_STATUS_KNOWN, A))
            self.assertEqual(self.ed_logon(A_AT, ED_SEED, now=4.0, legacy=A)[1], 0)
            self.assertEqual(self.heartbeat(A_AT, xuid=A, now=5.0)[1], 0)
            self.assertEqual(self.server.friends[A], {B})
            self.assertEqual(self.server.stats[(1, A)], {1: (1, 42)})

    def test_ed_upgrade_refuses_bad_hmac_signature_server_key_or_wrong_status(self):
        self.server = mm.Matchmaker(random_bytes=self.random, server_key=SERVER_SEED)
        self.assertEqual(self.logon(A_AT, A, now=0.0)[1], 0)
        # Wrong HMAC is rejected BEFORE burning Ed25519 verify budget.
        req, status, xuid, nonce, server_pub, _ = self.ed_challenge(B_AT, ED_B, now=1.0, legacy=A)
        self.assertEqual((status, xuid), (mm.ED_STATUS_UPGRADE, A))
        before_ed = self.server.ed_global_count
        bad_hmac = ed_upgrade_body(req, A, OTHER_PROOF, ED_OTHER_SEED, nonce, server_pub)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_UPGRADE, bad_hmac), B_AT, 1.0, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        self.assertEqual(self.server.ed_global_count, before_ed)
        self.assertEqual(self.server.accounts[A].auth, "hmac")
        # Bound to another server's public key is refused.
        req, _, _, nonce, _, _ = self.ed_challenge(A_AT, ED_A, now=1.1, legacy=A)
        wrong_server = ed_upgrade_body(req, A, PROOF, ED_SEED, nonce, ED_OTHER_PUBLIC)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_UPGRADE, wrong_server), A_AT, 1.1, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        # Small-order public key is refused.
        req, _, _, nonce, server_pub, _ = self.ed_challenge(A_AT, ED_A, now=1.2, legacy=A)
        identity = (1).to_bytes(32, "little")
        small = ed_upgrade_body(req, A, PROOF, ED_SEED, nonce, server_pub, public=identity)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_UPGRADE, small), A_AT, 1.2, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        # Bad Ed25519 signature (mismatched signing seed) is refused.
        req, _, _, nonce, server_pub, _ = self.ed_challenge(A_AT, ED_A, now=1.3, legacy=A)
        bad_sig = ed_upgrade_body(req, A, PROOF, ED_OTHER_SEED, nonce, server_pub, public=ED_PUBLIC)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_UPGRADE, bad_sig), A_AT, 1.3, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        self.assertEqual(self.server.accounts[A].auth, "hmac")
        # ED_UPGRADE against a non-upgrade challenge (status 0) is refused.
        req, status, _, nonce, server_pub, _ = self.ed_challenge(C_AT, ED_B, now=1.4)
        self.assertEqual(status, mm.ED_STATUS_NEW)
        wrong_status = ed_upgrade_body(req, ED_B, PROOF, ED_OTHER_SEED, nonce, server_pub)
        self.assertEqual(mm.LOGGED_BODY.unpack(self.one(live(mm.ED_UPGRADE, wrong_status), C_AT, 1.4, mm.LOGGED))[1],
                         mm.E_ACCESSDENIED)
        # Fallback CHALLENGE under the same request id as an unanswered ED_CHALLENGE succeeds.
        req = self.next_request()
        self.ed_challenge(A_AT, ED_A, now=2.0, req=req, legacy=A)
        self.assertEqual(self.logon(A_AT, A, now=2.0, req=req)[1], 0)

    def test_hmac_cannot_squat_an_ed25519_xuid_with_its_public_key(self):
        # Seeing a player's Ed25519 public key on the wire must never let an attacker claim
        # that player's Ed25519 XUID by registering an HMAC account with answer = pubkey.
        self.assertNotEqual(mm.xuid_of(ED_PUBLIC), mm.xuid_of_ed(ED_PUBLIC))
        self.assertEqual(self.logon(B_AT, ED_A, proof=ED_PUBLIC, now=0.0)[1], mm.E_ACCESSDENIED)
        self.assertEqual(self.logon(B_AT, mm.xuid_of(ED_PUBLIC), proof=ED_PUBLIC, now=0.0)[1], 0)
        self.assertEqual(self.ed_logon(A_AT, ED_SEED, now=0.0)[1], 0)

    def test_small_order_ed25519_key_is_refused(self):
        identity = (1).to_bytes(32, "little")
        xuid = mm.xuid_of_ed(identity)
        req, _, _, _nonce, _, _ = self.ed_challenge(A_AT, xuid, now=0.0)
        sig = identity + bytes(32)
        body = mm.ED_LOGON_BODY.pack(req, xuid, identity, sig, BUILD, TITLE, 0, NO_KID, 6, b"KASUMI".ljust(15, b"\0"))
        logged = mm.LOGGED_BODY.unpack(self.one(live(mm.ED_LOGON, body), A_AT, 0.0, mm.LOGGED))
        self.assertEqual(logged[1], mm.E_ACCESSDENIED)
        self.assertNotIn(xuid, self.server.accounts)

    def test_ed_challenge_resend_uses_cached_signature_and_global_cap(self):
        with mock.patch.object(mm, "ED_PER_SECOND", 2), mock.patch.object(mm, "ED_GLOBAL_PER_SECOND", 3):
            req = self.next_request()
            with mock.patch.object(ed25519, "sign", wraps=ed25519.sign) as signed:
                first = self.ed_challenge(A_AT, ED_A, now=0.0, req=req)
                second = self.ed_challenge(A_AT, ED_A, now=0.0, req=req)
                self.assertEqual(first, second)
                self.assertEqual(signed.call_count, 1)  # resend did not re-sign or burn cap
                self.assertEqual(self.server.ed_global_count, 1)
            # One abusive address past ED_PER_SECOND must not burn the global cap for others.
            self.ed_challenge(A_AT, ED_A, now=0.0)  # A_AT count=2, global=2
            self.assertEqual(self.send(live(mm.ED_CHALLENGE, ed_challenge_body(self.next_request(), ED_A)), A_AT, 0.0), [])
            self.assertEqual(self.server.ed_global_count, 2)
            self.assertEqual(self.ed_challenge(B_AT, ED_B, now=0.0)[1], 0)  # global=3
            self.assertEqual(self.send(live(mm.ED_CHALLENGE, ed_challenge_body(self.next_request(), ED_B)), C_AT, 0.0), [])

    def test_ipv6_account_and_ed25519_caps_share_a_48_and_clean_keys(self):
        v6_a = ("2001:db8:1:1::1", 47701)
        v6_b = ("2001:db8:1:2::1", 47702)  # different /64, same /48
        v6_other = ("2001:db8:2:1::1", 47703)  # different /48
        with mock.patch.object(mm, "ED_PER_SECOND", 2), mock.patch.object(mm, "ACCOUNTS_PER_ADDRESS", 2):
            self.ed_challenge(v6_a, ED_A, now=0.0)
            self.ed_challenge(v6_b, ED_B, now=0.0)
            self.assertEqual(self.send(live(mm.ED_CHALLENGE, ed_challenge_body(self.next_request(), ED_A)), v6_b, 0.0), [])
            self.assertEqual(self.ed_challenge(v6_other, ED_A, now=0.0)[1], 0)
            # Registration cap also buckets by /48.
            self.assertEqual(self.logon(v6_a, A, now=0.0)[1], 0)
            self.assertEqual(self.logon(v6_b, B, now=0.0)[1], 0)
            self.assertEqual(self.logon(v6_b, C, now=0.0)[1], mm.E_FAIL)
            self.assertEqual(self.logon(v6_other, C, now=0.0)[1], 0)
        # IPv6 challenge_keys and cache_keys are keyed by source(sender) and cleaned on sweep.
        self.assertTrue(self.server.challenge_keys)
        self.assertEqual(self.put(v6_a, now=0.0)[1], 0)
        self.assertTrue(self.server.cache_keys)
        self.server.sweep(100.0)
        self.assertEqual(self.server.challenge_keys, {})
        self.assertEqual(self.server.cache_keys, {})

    def test_unreadable_store_is_never_overwritten_and_serve_refuses_to_start(self):
        cases = (
            ("corrupt", "{not json"),
            ("future version", json.dumps({"version": mm.STORE_VERSION + 1})),
            ("malformed server_key", json.dumps({"version": mm.STORE_VERSION, "server_key": "deadbeef"})),
            ("whitespace server_key", json.dumps({"version": mm.STORE_VERSION, "server_key": "aa " * 16 + "aa" * 8})),
        )
        for label, contents in cases:
            with self.subTest(label), tempfile.TemporaryDirectory() as folder:
                path = os.path.join(folder, "live.json")
                Path(path).write_text(contents, encoding="utf-8")
                with contextlib.redirect_stderr(io.StringIO()):
                    server = mm.Matchmaker(store=path, random_bytes=self.random)
                    self.assertTrue(server.store_unreadable)
                    self.assertFalse(server.dirty)
                    server.dirty = True
                    self.assertFalse(server.save(1.0))
                    self.assertEqual(Path(path).read_text(encoding="utf-8"), contents)
                    with self.assertRaises(RuntimeError):
                        asyncio.run(mm.serve("127.0.0.1", 0, False, 0.0, store=path))
                    self.assertEqual(Path(path).read_text(encoding="utf-8"), contents)

    def test_store_skips_bad_length_and_small_order_keys(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            identity = (1).to_bytes(32, "little")
            off_curve = (2).to_bytes(32, "little")
            doc = {
                "version": mm.STORE_VERSION,
                "server_key": SERVER_SEED.hex(),
                "accounts": [
                    {"xuid": ED_A, "auth": "ed25519", "pubkey": (ED_PUBLIC + b"\x00").hex(),
                     "gamertag": "LONG", "title": TITLE},
                    {"xuid": mm.xuid_of_ed(identity), "auth": "ed25519", "pubkey": identity.hex(),
                     "gamertag": "TORSION", "title": TITLE},
                    {"xuid": mm.xuid_of_ed(off_curve), "auth": "ed25519", "pubkey": off_curve.hex(),
                     "gamertag": "OFFCURVE", "title": TITLE},
                    {"xuid": A, "proof": (b"\x11" * 33).hex(), "gamertag": "HMACLONG", "title": TITLE},
                    {"xuid": B, "proof": hashlib.sha256(OTHER_PROOF).hexdigest(), "gamertag": "GOOD", "title": TITLE},
                ],
            }
            Path(path).write_text(json.dumps(doc), encoding="utf-8")
            with contextlib.redirect_stderr(io.StringIO()):
                reloaded = mm.Matchmaker(store=path, random_bytes=self.random)
            self.assertFalse(reloaded.store_unreadable)
            self.assertEqual(set(reloaded.accounts), {B})

    def test_every_live_kind_has_a_handler(self):
        self.assertEqual(set(mm.LIVE_HANDLERS), set(mm.LIVE_CHECKS))
        self.assertEqual(mm.DONE_HEAD, mm.header(mm.DONE))

    def test_removing_a_friend_leaves_no_empty_sets(self):
        self.server.add_friend(A, B)
        self.server.drop_friend(A, B)
        self.assertEqual(self.server.friends, {})

    def _tv_watch(self, sender, kid, action, req=50, now=1.0):
        return self.send(live(mm.TV_WATCH, mm.TV_WATCH_BODY.pack(req, kid, action)), sender, now)

    def _tv_lobby_state(self, sender, kid, flags, f0, f1, settings=b"set", players=(), req=51, now=1.0):
        body = mm.TV_LOBBY_STATE_HEAD.pack(req, kid, flags, f0, f1, len(settings), len(players))
        body += settings + b"".join(mm.TV_PLAYER_ENTRY.pack(*p) for p in players)
        return self.send(live(mm.TV_LOBBY_STATE, body), sender, now)

    def _tv_publish(self, sender, kid, stream_kind, payload, now=1.0):
        body = mm.TV_PUBLISH_HEAD.pack(kid, stream_kind, len(payload)) + payload
        return self.send(live(mm.TV_PUBLISH, body), sender, now)

    def test_tv_list_includes_full_public_excludes_private_and_sorts_fights_first(self):
        self.online()
        # A hosts a waiting public lobby (open), B hosts a FULL public lobby (in fight).
        kid_wait = self.put(A_AT, req=10, slots=(1, 7, 0, 0), now=1.0)[2]
        kid_full = self.put(B_AT, req=11, slots=(2, 0, 0, 0), now=1.1)[2]
        # B also hosts an invite-only private lobby (0 public slots) which must stay hidden.
        self.put(B_AT, req=12, slots=(0, 0, 1, 3), now=1.2)
        self._tv_lobby_state(B_AT, kid_full, mm.TV_FLAG_IN_FIGHT, B, A,
                             players=((B, 0x0a000102, b"AYANE".ljust(16, b"\0"), 0x80),), req=13, now=1.3)
        answers = self.send(live(mm.TV_LIST, mm.TV_LIST_BODY.pack(14)), C_AT, 1.4)
        rows = [p[mm.ASKED - mm.TOKEN:] for p, to in answers if to == C_AT and p[5] == mm.TV_ROW]
        self.assertEqual(len(rows), 2)
        # Active full fight must sort before waiting lobby, and private lobby must be absent.
        req, hr, idx0, total0 = mm.TV_ROW_HEAD.unpack_from(rows[0])
        self.assertEqual((req, hr, idx0, total0), (14, mm.HRESULT_OK, 0, 2))
        r0 = mm.TV_ROW_BODY.unpack_from(rows[0], mm.TV_ROW_HEAD.size)
        r1 = mm.TV_ROW_BODY.unpack_from(rows[1], mm.TV_ROW_HEAD.size)
        self.assertEqual(r0[0], kid_full)
        self.assertEqual(r0[9] & mm.TV_FLAG_IN_FIGHT, mm.TV_FLAG_IN_FIGHT)
        self.assertEqual(r1[0], kid_wait)
        self.assertEqual(r1[9] & mm.TV_FLAG_IN_FIGHT, 0)

    def test_tv_score_rides_the_host_lobby_row_while_fighting(self):
        self.online()
        kid = self.put(A_AT, req=10, slots=(2, 6, 0, 0), now=1.0)[2]
        self._tv_lobby_state(A_AT, kid, mm.TV_FLAG_IN_FIGHT, A, B, req=11, now=1.1)
        score = mm.TV_SCORE_TAIL.pack(45, 5, 120, 240, 13, -10, 240)

        def row(now, req):
            answers = self.send(live(mm.TV_LIST, mm.TV_LIST_BODY.pack(req)), C_AT, now)
            packet = [p[mm.ASKED - mm.TOKEN:] for p, to in answers if to == C_AT and p[5] == mm.TV_ROW][0]
            fixed = mm.TV_ROW_HEAD.size + mm.TV_ROW_BODY.size
            attributes = mm.TV_ROW_BODY.unpack_from(packet, mm.TV_ROW_HEAD.size)[-1]
            return packet[fixed + attributes:]

        # Only the lobby's host can set it.
        self.send(live(mm.TV_SCORE, mm.TV_SCORE_BODY.pack(12, kid) + score), B_AT, 1.2)
        self.assertEqual(row(1.3, 13), b"")
        self.assertEqual(self.send(live(mm.TV_SCORE, mm.TV_SCORE_BODY.pack(14, kid) + score), A_AT, 1.4), [])
        self.assertEqual(row(1.5, 15), score)
        # A stale scoreboard, or one from a fight that ended, is not shown.
        self.assertEqual(row(1.4 + mm.TV_SCORE_SECONDS + 0.1, 16), b"")
        self.send(live(mm.TV_SCORE, mm.TV_SCORE_BODY.pack(17, kid) + score), A_AT, 7.0)
        self._tv_lobby_state(A_AT, kid, 0, A, B, req=18, now=7.1)
        self.assertEqual(row(7.2, 19), b"")
        # A malformed one is dropped by the length check.
        self.assertEqual(self.send(live(mm.TV_SCORE, mm.TV_SCORE_BODY.pack(20, kid) + score[:-1]), A_AT, 7.3), [])

    def test_tv_watch_on_demand_publish_cached_header_and_first_frame_flag(self):
        self.online()
        kid = self.put(A_AT, req=10, slots=(2, 0, 0, 0), now=1.0)[2]
        self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(11, kid, 2) + struct.pack(">QQ", A, B)), A_AT, 1.1)
        self._tv_lobby_state(A_AT, kid, mm.TV_FLAG_IN_FIGHT, A, B, settings=b"S" * 49, req=12, now=1.2)
        # With 0 spectators, publishing fans out to nobody.
        out0 = self._tv_publish(A_AT, kid, mm.TV_STREAM_FRAME, b"frame0", now=1.3)
        self.assertEqual([p for p, _ in out0 if p[5] == mm.TV_FRAME], [])
        # C starts watching -> receives TV_STATUS + TV_STATE (public_open == 0 for full lobby); host/fighter receive TV_NOTIFY(VIEWERS=1).
        out_w = self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=13, now=1.4)
        self.assertTrue(any(to == C_AT and p[5] == mm.TV_STATUS for p, to in out_w))
        state_pkts = [p for p, to in out_w if to == C_AT and p[5] == mm.TV_STATE]
        self.assertEqual(len(state_pkts), 1)
        st_head = mm.TV_STATE_HEAD.unpack_from(state_pkts[0], mm.ASKED - mm.TOKEN)
        self.assertEqual(st_head[5], 0)  # public_open == 0 on a 2/2 full lobby
        notifies = [mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])
                    for p, to in out_w if to == A_AT and p[5] == mm.TV_NOTIFY]
        self.assertEqual(len(notifies), 1)
        self.assertEqual((notifies[0][1], notifies[0][2], notifies[0][4]), (mm.TV_EVENT_VIEWERS, 1, A))
        # Fighter publishes header + two frames: first frame carries TV_FRAME_FIRST, second does not.
        self._tv_publish(A_AT, kid, mm.TV_STREAM_HEADER, b"HDR", now=1.5)
        f1 = self._tv_publish(A_AT, kid, mm.TV_STREAM_FRAME, b"F1", now=1.6)
        f2 = self._tv_publish(A_AT, kid, mm.TV_STREAM_FRAME, b"F2", now=1.7)
        h1 = mm.TV_FRAME_HEAD.unpack_from(f1[0][0], mm.ASKED - mm.TOKEN)
        h2 = mm.TV_FRAME_HEAD.unpack_from(f2[0][0], mm.ASKED - mm.TOKEN)
        self.assertEqual((h1[1], h1[2]), (mm.TV_STREAM_FRAME, mm.TV_FRAME_FIRST))
        self.assertEqual((h2[1], h2[2]), (mm.TV_STREAM_FRAME, 0))
        # A 4th player tuning in mid-round immediately receives the cached TV_STREAM_HEADER.
        d_proof = proof_for(bytes((3,)) * 32)
        d_xuid = xuid_for(d_proof)
        d_at = ("198.51.100.77", 45000)
        self.logon(d_at, d_xuid, d_proof, b"RYU", now=1.8)
        out_d = self._tv_watch(d_at, kid, mm.TV_ACTION_WATCH, req=14, now=1.9)
        headers = [p for p, to in out_d if to == d_at and p[5] == mm.TV_FRAME]
        self.assertEqual(len(headers), 1)
        self.assertTrue(headers[0].endswith(b"HDR"))

    def test_tv_state_never_lists_the_viewer_as_a_player(self):
        self.online()
        kid = self.put(A_AT, req=10, slots=(1, 7, 0, 0), now=1.0)[2]
        # A's last state still lists C, who just backed out of the lobby, as fighter 1.
        players = ((A, 0x0a000101, b"KASUMI".ljust(16, b"\0"), 0x80),
                   (C, 0x0a000103, b"HAYATE".ljust(16, b"\0"), 0x00),
                   (B, 0x0a000102, b"AYANE".ljust(16, b"\0"), 0x00))
        self._tv_lobby_state(A_AT, kid, 0, A, C, players=players, req=11, now=1.1)
        out = self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=12, now=1.2)
        states = [p for p, to in out if to == C_AT and p[5] == mm.TV_STATE]
        self.assertEqual(len(states), 1)
        offset = mm.ASKED - mm.TOKEN
        head = mm.TV_STATE_HEAD.unpack_from(states[0], offset)
        self.assertEqual((head[6], head[7]), (A, 0))
        settings_len, count = head[8], head[9]
        entries = offset + mm.TV_STATE_HEAD.size + settings_len
        xuids = [mm.TV_PLAYER_ENTRY.unpack_from(states[0], entries + i * mm.TV_PLAYER_ENTRY.size)[0]
                 for i in range(count)]
        self.assertEqual(xuids, [A, B])
        # Another viewer still sees the host's state unchanged.
        out_b = self._tv_watch(B_AT, kid, mm.TV_ACTION_WATCH, req=13, now=1.3)
        head_b = mm.TV_STATE_HEAD.unpack_from(
            [p for p, to in out_b if to == B_AT and p[5] == mm.TV_STATE][0], offset)
        self.assertEqual((head_b[6], head_b[7], head_b[9]), (A, C, 2))

    def test_tv_publisher_failover_and_single_publisher_arbitration(self):
        self.online()
        kid = self.put(A_AT, req=10, slots=(2, 0, 0, 0), now=1.0)[2]
        self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(11, kid, 2) + struct.pack(">QQ", A, B)), A_AT, 1.1)
        self._tv_lobby_state(A_AT, kid, mm.TV_FLAG_IN_FIGHT, A, B, req=12, now=1.2)
        self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=13, now=1.3)
        # A publishes; B's simultaneous publish is dropped while A is fresh.
        self.assertTrue(any(p[5] == mm.TV_FRAME for p, _ in self._tv_publish(A_AT, kid, mm.TV_STREAM_FRAME, b"A1", now=1.4)))
        self.assertFalse(any(p[5] == mm.TV_FRAME for p, _ in self._tv_publish(B_AT, kid, mm.TV_STREAM_FRAME, b"B1", now=1.5)))
        # After TV_PUBLISHER_SILENT (1.5 s), B seamlessly takes over.
        out_b = self._tv_publish(B_AT, kid, mm.TV_STREAM_FRAME, b"B2", now=3.5)
        self.assertTrue(any(to == C_AT and p[5] == mm.TV_FRAME and p.endswith(b"B2") for p, to in out_b))

    def test_tv_waitlist_reserves_slot_blocks_sniping_and_advances_on_timeout(self):
        self.online()
        d_proof, e_proof = proof_for(bytes((4,)) * 32), proof_for(bytes((5,)) * 32)
        d_xuid, e_xuid = xuid_for(d_proof), xuid_for(e_proof)
        d_at, e_at = ("198.51.100.80", 45001), ("198.51.100.81", 45002)
        self.logon(d_at, d_xuid, d_proof, b"HITOMI", now=0.1)
        self.logon(e_at, e_xuid, e_proof, b"ZACK", now=0.2)
        # Full 2/2 public lobby hosted by A.
        kid = self.put(A_AT, req=10, slots=(2, 0, 0, 0), now=1.0)[2]
        self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=11, now=1.1)
        self._tv_watch(d_at, kid, mm.TV_ACTION_WATCH, req=12, now=1.2)
        # C then D join the waitlist.
        out_c = self._tv_watch(C_AT, kid, mm.TV_ACTION_WAITLIST_JOIN, req=13, now=1.3)
        st_c = mm.TV_STATUS_BODY.unpack(out_c[0][0][mm.ASKED - mm.TOKEN:])
        self.assertEqual((st_c[5], st_c[6]), (1, 0))  # pos 1, no offer yet
        out_d = self._tv_watch(d_at, kid, mm.TV_ACTION_WAITLIST_JOIN, req=14, now=1.4)
        st_d = mm.TV_STATUS_BODY.unpack(out_d[0][0][mm.ASKED - mm.TOKEN:])
        self.assertEqual((st_d[5], st_d[6]), (2, 0))  # pos 2
        # A slot opens! C receives a 10 s slot offer.
        out_open = self.send(live(mm.SESSION_PUT, put_body(req=15, kid=kid, slots=(1, 1, 0, 0))), A_AT, 2.0)
        offers = [mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])
                  for p, to in out_open if to == C_AT and p[5] == mm.TV_NOTIFY]
        self.assertEqual(len(offers), 1)
        self.assertEqual((offers[0][1], offers[0][2]), (mm.TV_EVENT_SLOT_OFFER, int(mm.TV_OFFER_SECONDS)))
        # Random player E searching OptiMatch/FIND CANNOT snipe the reserved slot, and watching sees public_open == 0.
        srch = self.send(live(mm.SEARCH, search_body(req=16)), e_at, 2.5)
        self.assertEqual(mm.RESULT_BODY.unpack_from(srch[0][0], mm.ASKED - mm.TOKEN)[3], 0)
        find_e = self.send(live(mm.FIND, mm.FIND_BODY.pack(17, kid)), e_at, 2.6)
        self.assertEqual(mm.RESULT_BODY.unpack_from(find_e[0][0], mm.ASKED - mm.TOKEN)[1], mm.E_INVALIDARG)
        out_ew = self._tv_watch(e_at, kid, mm.TV_ACTION_WATCH, req=19, now=2.65)
        e_state = [p for p, to in out_ew if to == e_at and p[5] == mm.TV_STATE][0]
        self.assertEqual(mm.TV_STATE_HEAD.unpack_from(e_state, mm.ASKED - mm.TOKEN)[5], 0)
        self._tv_watch(e_at, kid, mm.TV_ACTION_LEAVE, req=20, now=2.66)
        # C CAN FIND the reserved slot.
        find_c = self.send(live(mm.FIND, mm.FIND_BODY.pack(18, kid)), C_AT, 2.7)
        self.assertEqual(mm.RESULT_BODY.unpack_from(find_c[0][0], mm.ASKED - mm.TOKEN)[1], mm.HRESULT_OK)
        # If C lets the 10 s hold expire, C gets OFFER_EXPIRED and D immediately gets SLOT_OFFER.
        swept = self.server.sweep(12.5)
        self.assertTrue(any(to == C_AT and p[5] == mm.TV_NOTIFY and
                            mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_OFFER_EXPIRED
                            for p, to in swept))
        self.assertTrue(any(to == d_at and p[5] == mm.TV_NOTIFY and
                            mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_SLOT_OFFER
                            for p, to in swept))

    def test_tv_lobby_close_notifies_spectators_and_friends_see_spectating(self):
        self.online()
        # Make B and C friends.
        self.send(live(mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(10, 1, C, 0, NO_KID)), B_AT, 1.0)
        self.send(live(mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(11, 2, B, 1, NO_KID)), C_AT, 1.1)
        kid = self.put(A_AT, req=12, slots=(1, 7, 0, 0), now=1.2)[2]
        self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=13, now=1.3)
        # B queries friends list: sees C with FRIEND_ONLINE | FRIEND_SPECTATING and the watched kid (NOT FRIEND_PLAYING).
        f_out = self.send(live(mm.FRIENDS, mm.FRIENDS_BODY.pack(14)), B_AT, 1.4)
        frow = mm.FRIEND_BODY.unpack(f_out[0][0][mm.ASKED - mm.TOKEN:])
        self.assertEqual(frow[3], C)
        self.assertTrue(frow[5] & mm.FRIEND_SPECTATING)
        self.assertFalse(frow[5] & mm.FRIEND_PLAYING)
        self.assertEqual(frow[7], kid)
        # A deletes the session -> C receives TV_EVENT_CLOSED.
        del_out = self.send(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(15, kid)), A_AT, 1.5)
        closed = [mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])
                  for p, to in del_out if to == C_AT and p[5] == mm.TV_NOTIFY]
        self.assertEqual(len(closed), 1)
        self.assertEqual(closed[0][1], mm.TV_EVENT_CLOSED)

    def test_tv_private_lobby_rejected_and_per_address_cap_enforced(self):
        self.online()
        priv = self.put(A_AT, req=10, slots=(0, 0, 1, 3), now=1.0)[2]
        out_priv = self._tv_watch(C_AT, priv, mm.TV_ACTION_WATCH, req=11, now=1.1)
        self.assertEqual(mm.TV_STATUS_BODY.unpack(out_priv[0][0][mm.ASKED - mm.TOKEN:])[1], mm.E_INVALIDARG)
        # Register 5 accounts across two minutes from one IP (to stay under ACCOUNTS_PER_ADDRESS=4/min),
        # then refresh the first four so all 5 are online at once; the 5th TV_WATCH hits TV_SPECTATORS_PER_ADDRESS.
        viewers = []
        for i in range(mm.TV_SPECTATORS_PER_ADDRESS + 1):
            pr = proof_for(bytes((20 + i,)) * 32)
            xu = xuid_for(pr)
            ep = ("198.51.100.99", 46000 + i)
            t = 1.3 + i * 0.01 if i < mm.ACCOUNTS_PER_ADDRESS else 62.0 + i * 0.01
            self.logon(ep, xu, pr, f"VIEW{i}".encode(), now=t)
            viewers.append((ep, xu, pr, f"VIEW{i}".encode()))
        # Keep A and all 5 viewers online at t=65.0.
        self.logon(A_AT, A, PROOF, b"KASUMI", now=65.0)
        pub = self.put(A_AT, req=12, slots=(1, 7, 0, 0), now=65.1)[2]
        for i, (ep, xu, pr, tag) in enumerate(viewers):
            self.logon(ep, xu, pr, tag, now=65.2 + i * 0.01)
            res = self._tv_watch(ep, pub, mm.TV_ACTION_WATCH, req=20 + i, now=65.3 + i * 0.01)
            hr = mm.TV_STATUS_BODY.unpack(res[0][0][mm.ASKED - mm.TOKEN:])[1]
            self.assertEqual(hr, mm.HRESULT_OK if i < mm.TV_SPECTATORS_PER_ADDRESS else mm.E_FAIL)

    def test_tv_status_sweep_private_toggle_reservation_join_and_failover(self):
        self.online()
        d_proof = proof_for(b"\x07" * 32)
        d_xuid = xuid_for(d_proof)
        d_at = ("198.51.100.77", 47007)
        self.logon(d_at, d_xuid, d_proof, b"HITOMI", now=1.0)
        kid = self.put(A_AT, req=10, slots=(2, 0, 0, 0), now=1.1)[2]
        self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(11, kid, 2) + struct.pack(">QQ", A, B)), A_AT, 1.2)
        self._tv_watch(C_AT, kid, mm.TV_ACTION_WATCH, req=12, now=1.3)
        self._tv_watch(d_at, kid, mm.TV_ACTION_WATCH, req=13, now=1.4)
        self._tv_watch(C_AT, kid, mm.TV_ACTION_WAITLIST_JOIN, req=14, now=1.5)
        self._tv_watch(d_at, kid, mm.TV_ACTION_WAITLIST_JOIN, req=15, now=1.6)
        # Opening 1 slot offers it to C.
        self.send(live(mm.SESSION_PUT, put_body(16, kid, (1, 1, 0, 0))), A_AT, 2.0)
        # live_status() must not sweep and drop pending offer expiry pushes.
        self.server.live_status(15.0)
        self.assertEqual(self.server.sessions[kid].tv.reserved_xuid, C)
        # Re-open at t=2.0 flow: C accepts and switches presence to PRESENCE_SESSION;
        # D must NOT receive a slot offer before the host's SESSION_PUT confirms a free slot.
        self.server.sessions[kid].tv.reserved_until = 20.0
        req_c, known_c, nonce_c = self.challenge(C_AT, C, now=3.0)
        logon_c = self.send(live(mm.LOGON, logon_body(req_c, C, THIRD_PROOF, BUILD, TITLE, mm.PRESENCE_SESSION,
                                                      kid, b"HAYATE", nonce_c if known_c else None)), C_AT, 3.0)
        self.assertFalse(any(to == d_at and p[5] == mm.TV_NOTIFY and
                             mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_SLOT_OFFER
                             for p, to in logon_c))
        # A subsequent host MEMBERS packet before SESSION_PUT must also NOT offer the occupied slot to D.
        members_out = self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(20, kid, 3) + struct.pack(">QQQ", A, B, C)),
                                A_AT, 3.5)
        self.assertFalse(any(to == d_at and p[5] == mm.TV_NOTIFY and
                             mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_SLOT_OFFER
                             for p, to in members_out))
        # Also verify the MEMBERS-before-LOGON path: if MEMBERS consumes a reservation, a second MEMBERS
        # before SESSION_PUT must still keep pending_join_xuid and not offer the occupied slot.
        e_proof = proof_for(b"\x08" * 32)
        e_xuid = xuid_for(e_proof)
        e_at = ("198.51.100.88", 47008)
        self.logon(e_at, e_xuid, e_proof, b"LEIFANG", now=3.6)
        self._tv_watch(e_at, kid, mm.TV_ACTION_WATCH, req=21, now=3.65)
        self._tv_watch(e_at, kid, mm.TV_ACTION_WAITLIST_JOIN, req=22, now=3.7)
        self.send(live(mm.SESSION_PUT, put_body(23, kid, (2, 1, 0, 0))), A_AT, 3.75)  # offers slot to D
        self.assertEqual(self.server.sessions[kid].tv.reserved_xuid, d_xuid)
        m1 = self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(24, kid, 4) + struct.pack(">QQQQ", A, B, C, d_xuid)),
                       A_AT, 3.8)
        m2 = self.send(live(mm.MEMBERS, mm.MEMBERS_BODY.pack(25, kid, 4) + struct.pack(">QQQQ", A, B, C, d_xuid)),
                       A_AT, 3.85)
        self.assertFalse(any(to == e_at and p[5] == mm.TV_NOTIFY and
                             mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_SLOT_OFFER
                             for p, to in m1 + m2))
        self.send(live(mm.SESSION_PUT, put_body(26, kid, (3, 0, 0, 0))), A_AT, 3.9)
        self._tv_watch(e_at, kid, mm.TV_ACTION_LEAVE, req=27, now=3.95)
        # Active fight: A is publisher; if A goes silent past TV_PUBLISHER_SILENT, sweep fails over to B.
        self._tv_lobby_state(A_AT, kid, mm.TV_FLAG_IN_FIGHT, A, B, req=17, now=4.0)
        self.assertEqual(self.server.sessions[kid].tv.publisher_xuid, A)
        self.server.sessions[kid].tv.publisher_seen = 4.0
        failover = self.server.sweep(4.0 + mm.TV_PUBLISHER_SILENT + 0.5)
        self.assertEqual(self.server.sessions[kid].tv.publisher_xuid, B)
        self.assertTrue(any(to == B_AT and p[5] == mm.TV_NOTIFY and
                            mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[4] == B
                            for p, to in failover))
        # Converting a watched public lobby to private evicts spectators with TV_EVENT_CLOSED.
        priv_out = self.send(live(mm.SESSION_PUT, mm.SESSION_PUT_BODY.pack(18, kid, 0, 0, 2, 2, 0)), A_AT, 6.5)
        self.assertTrue(any(to == d_at and p[5] == mm.TV_NOTIFY and
                            mm.TV_NOTIFY_BODY.unpack(p[mm.ASKED - mm.TOKEN:])[1] == mm.TV_EVENT_CLOSED
                            for p, to in priv_out))
        self.assertEqual(self.server.tv.spectator_count, 0)
        self.assertEqual(self._tv_lobby_state(A_AT, kid, mm.TV_FLAG_IN_FIGHT, A, B, req=19, now=6.6), [])


# The shared byte vectors: one session that sends every Live kind, so the C
# client in recomp-runtime/live_client.c and this server cannot drift apart.
VECTOR_SECRET = bytes(range(32))
VECTOR_GAMERTAG = b"KASUMI"


VECTOR_SERVER_KEY = hashlib.sha256(b"doa2u-live vector server").digest()


def live_identity(secret=VECTOR_SECRET):
    """The XUID, proof and key a client derives from a secret, and its Ed25519 seed, key and XUID."""
    proof = hashlib.sha256(b"doa2u-live" + secret).digest()
    seed = ed_seed_for(secret)
    public = ed25519.public_key(seed)
    return {"secret": secret.hex(), "xuid": xuid_for(proof), "proof": proof.hex(),
            "key": hashlib.sha256(proof).hexdigest(), "ed_seed": seed.hex(), "ed_key": public.hex(),
            "ed_xuid": mm.xuid_of_ed(public)}


class VectorClient:
    """One player's side of the transcript: its nonce, its cookie and its request ids."""

    def __init__(self, server, sender, tag, digest=BUILD):
        self.server, self.sender, self.tag, self.digest = server, sender, tag, digest
        self.nonce = mm.endpoint(sender) + b"\0\0"  # 8 bytes, as a socket's nonce is
        self.cookie = bytes(8)
        self.request = 0

    def send(self, kind, body, now):
        """Sends one request; returns the packet and this player's answers."""
        self.request += 1
        packet = mm.header(kind) + self.nonce + self.cookie + struct.pack(">I", self.request) + body
        return packet, self.hear(packet, now)

    def retry(self, packet, now):
        """Sends the same request, id and all, with the cookie the server just gave."""
        packet = packet[:mm.ASKED - mm.TOKEN] + self.cookie + packet[mm.ASKED:]
        return packet, self.hear(packet, now)

    def logon(self, xuid, proof, now, state=0, kid=NO_KID, heartbeat=False):
        """A whole logon, as live_client.c does it: CHALLENGE, again with the cookie when the
        server asks, then LOGON under the same request id. Returns the packets and the answers.
        A heartbeat's CHALLENGE is followed at once by MEMBERS, empty for a player in no session."""
        packet, answers = self.send(mm.CHALLENGE, mm.CHALLENGE_BODY.pack(0, xuid)[4:], now)
        requests = [packet]
        challenge = self.request
        if heartbeat:
            members, heard = self.send(mm.MEMBERS, mm.MEMBERS_BODY.pack(0, NO_KID, 0)[4:], now)
            assert heard == []
            requests.append(members)
        if [answer[5] for answer in answers] == [mm.COOKIE]:  # the first ask, with no cookie
            packet, again = self.retry(packet, now)
            requests.append(packet)
            answers = answers + again
        assert answers[-1][5] == mm.NONCE
        _, known, nonce = mm.NONCE_BODY.unpack(answers[-1][mm.ASKED - mm.TOKEN:])
        body = logon_body(challenge, xuid, proof, self.digest, TITLE, state, kid, self.tag,
                          nonce if known else None)
        packet = mm.header(mm.LOGON) + self.nonce + self.cookie + body
        requests.append(packet)
        return requests, answers + self.hear(packet, now)

    def ed_logon(self, seed, legacy_xuid, now, state=0, kid=NO_KID):
        """An Ed25519 logon, as live_client.c does it: ED_CHALLENGE, again with the cookie when the
        server asks, then ED_LOGON under the same request id."""
        xuid = mm.xuid_of_ed(ed25519.public_key(seed))
        packet, answers = self.send(mm.ED_CHALLENGE, mm.ED_CHALLENGE_BODY.pack(0, xuid, legacy_xuid)[4:], now)
        requests = [packet]
        challenge = self.request
        if [answer[5] for answer in answers] == [mm.COOKIE]:  # the first ask, with no cookie
            packet, again = self.retry(packet, now)
            requests.append(packet)
            answers = answers + again
        assert answers[-1][5] == mm.ED_NONCE
        _, _, target, nonce, _, _ = mm.ED_NONCE_BODY.unpack(answers[-1][mm.ASKED - mm.TOKEN:])
        body = ed_logon_body(challenge, seed, nonce, xuid=target, digest=self.digest, state=state, kid=kid,
                             tag=self.tag)
        packet = mm.header(mm.ED_LOGON) + self.nonce + self.cookie + body
        requests.append(packet)
        return requests, answers + self.hear(packet, now)

    def heartbeat(self, xuid, now, state, kid):
        """An Ed25519 account's heartbeat, followed at once by MEMBERS, empty for a player in no session."""
        packet, answers = self.send(mm.HEARTBEAT, mm.HEARTBEAT_BODY.pack(0, xuid, state, kid)[4:], now)
        members, heard = self.send(mm.MEMBERS, mm.MEMBERS_BODY.pack(0, NO_KID, 0)[4:], now)
        assert heard == []
        return [packet, members], answers

    def hear(self, packet, now):
        answers = []
        for answer, to in self.server.handle(packet, self.sender, now):
            if to != self.sender:
                continue
            if answer[5] == mm.COOKIE:
                self.cookie = answer[mm.ASKED - mm.TOKEN:][:mm.TOKEN]
            answers.append(answer)
        return answers


def live_vectors():
    """The transcript tools/live_vectors.json holds; every kind appears once."""
    identity = live_identity()
    me = identity["ed_xuid"]  # the client logs on with its Ed25519 account; B and C keep HMAC ones
    serial = 0

    def random_bytes(count):
        nonlocal serial
        serial += 1
        return bytes((serial * 41 + i) & 0xff for i in range(count))

    server = mm.Matchmaker(secret=VECTOR_SECRET, random_bytes=random_bytes, server_key=VECTOR_SERVER_KEY)
    steps = []
    now = 0.0

    # Two other players, online and in sessions of their own, so search, find,
    # connect, friends and invites have someone to act on.
    b, c = VectorClient(server, B_AT, b"AYANE"), VectorClient(server, C_AT, b"HAYATE")
    b.logon(B, OTHER_PROOF, now)
    c.logon(C, THIRD_PROOF, now)
    b_kid = mm.SESSION_OK_BODY.unpack(b.send(mm.SESSION_PUT, mm.SESSION_PUT_BODY.pack(
        0, NO_KID, 1, 7, 0, 0, 0)[4:], now)[1][0][mm.ASKED - mm.TOKEN:])[2]
    c_kid = mm.SESSION_OK_BODY.unpack(c.send(mm.SESSION_PUT, mm.SESSION_PUT_BODY.pack(
        0, NO_KID, 1, 7, 0, 0, 0)[4:], now)[1][0][mm.ASKED - mm.TOKEN:])[2]
    b.logon(B, OTHER_PROOF, now, state=0x13, kid=b_kid)
    c.logon(C, THIRD_PROOF, now, state=0x13, kid=c_kid)
    ina_c = struct.unpack(">I", server.accounts[C].ina)[0]
    server.add_friend(me, C)
    server.requests[(B, me)] = now
    server.invites[(B, me)] = mm.Invite(b_kid, None, now)
    server.mutes[me] = {B, C}
    # C's own row on board 1, as C's client would write it after a match.
    c.send(mm.STAT_WRITE, mm.STAT_WRITE_BODY.pack(0, 1, C, 1)[4:] + mm.STAT_ITEM.pack(1, 1, 300), now)

    a = VectorClient(server, A_AT, VECTOR_GAMERTAG)

    def step(call, kind, body, now, **fields):
        packet, answers = a.send(kind, body, now)
        requests = [packet.hex()]
        if [answer[5] for answer in answers] == [mm.COOKIE]:  # the first ask, with no cookie
            first = answers
            packet, answers = a.retry(packet, now)
            requests.append(packet.hex())
            answers = first + answers
        entry = {"call": call, "kind": kind, "requests": requests,
                 "answers": [answer.hex() for answer in answers]}
        entry.update(fields)
        steps.append(entry)
        return answers

    def step_group(call, kind, bodies, now, **fields):
        requests, answers = [], []
        for body in bodies:
            packet, heard = a.send(kind, body, now)
            requests.append(packet.hex())
            answers.extend(heard)
        entry = {"call": call, "kind": kind, "requests": requests,
                 "answers": [answer.hex() for answer in answers]}
        entry.update(fields)
        steps.append(entry)
        return answers

    def step_logon(call, now, heartbeat=False, **presence):
        if heartbeat:
            requests, answers = a.heartbeat(me, now, **presence)
        else:
            requests, answers = a.ed_logon(bytes.fromhex(identity["ed_seed"]), identity["xuid"], now, **presence)
        entry = {"call": call, "kind": mm.HEARTBEAT if heartbeat else mm.ED_LOGON,
                 "requests": [packet.hex() for packet in requests],
                 "answers": [answer.hex() for answer in answers]}
        if presence:
            entry.update(state=presence["state"], kid=presence["kid"].hex())
        steps.append(entry)
        return answers

    now += 0.5
    # The first logon of this XUID: the server has no account, so the ED_LOGON registers its public key.
    answers = step_logon("logon", now)
    assert [answer[5] for answer in answers] == [mm.COOKIE, mm.ED_NONCE, mm.LOGGED]
    assert answers[1][mm.ASKED - mm.TOKEN + 4] == 0
    now += 0.25
    answers = step("session_create", mm.SESSION_PUT,
                   mm.SESSION_PUT_BODY.pack(0, NO_KID, 1, 7, 0, 0, 2)[4:] + b"\x11\x22", now,
                   slots=[1, 7, 0, 0], attrs="1122")
    kid_a = mm.SESSION_OK_BODY.unpack(answers[0][mm.ASKED - mm.TOKEN:])[2]
    now += 0.25
    step("session_update", mm.SESSION_PUT,
         mm.SESSION_PUT_BODY.pack(0, kid_a, 2, 6, 0, 0, 1)[4:] + b"\x33", now,
         kid=kid_a.hex(), slots=[2, 6, 0, 0], attrs="33")
    now += 0.25
    # The heartbeat: the account is online from this socket, so one HEARTBEAT keeps it there.
    answers = step_logon("presence", now, heartbeat=True, state=0x13, kid=kid_a)
    assert [answer[5] for answer in answers] == [mm.LOGGED]
    assert mm.LOGGED_BODY.unpack(answers[0][mm.ASKED - mm.TOKEN:])[1] == mm.HRESULT_OK
    now += 0.25
    # The host names who its game let in; nothing answers.
    assert step("members", mm.MEMBERS, mm.MEMBERS_BODY.pack(0, kid_a, 2)[4:] + struct.pack(">2Q", me, C), now,
                kid=kid_a.hex(), xuids=[me, C]) == []
    assert server.sessions[kid_a].members == {me, C}
    now += 0.25
    step("search", mm.SEARCH, mm.SEARCH_BODY.pack(0, 0, 0)[4:], now, procedure=0, filters="")
    now += 0.25
    step("find", mm.FIND, mm.FIND_BODY.pack(0, c_kid)[4:], now, kid=c_kid.hex())
    now += 0.25
    step("connect", mm.CONNECT, mm.CONNECT_BODY.pack(0, ina_c)[4:], now, ina=ina_c)
    now += 0.25
    # The pair's LIVE_RELAY carries the addressee's virtual address and one
    # guest datagram, with no request id. The server forwards it as RELAY
    # to the other player, stamping in the sender's real virtual address.
    datagram = guest(ina=0x0a0100ff, port=1000)
    packet = mm.header(mm.LIVE_RELAY) + a.nonce + a.cookie + struct.pack(">I", ina_c) + datagram
    forwarded = [answer for answer, to in server.handle(packet, A_AT, now) if to == C_AT]
    assert len(forwarded) == 1
    steps.append({"call": "live_relay", "kind": mm.LIVE_RELAY, "requests": [packet.hex()], "answers": [],
                  "destination": ina_c, "port": 1000})
    steps.append({"call": "live_relay_forward", "kind": mm.RELAY, "requests": [],
                  "answers": [forwarded[0].hex()], "destination": ina_c,
                  "ina": struct.unpack(">I", server.accounts[me].ina)[0], "port": 1000})
    now += 0.25
    step("friends", mm.FRIENDS, mm.FRIENDS_BODY.pack(0)[4:], now)
    now += 0.25
    step("friend_request", mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(0, 1, C, 0, NO_KID)[4:], now,
         op=1, xuid=C, answer=0, kid=NO_KID.hex())
    now += 0.25
    step("friend_answer", mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(0, 2, B, 1, NO_KID)[4:], now,
         op=2, xuid=B, answer=1, kid=NO_KID.hex())
    now += 0.25
    step("friend_remove", mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(0, 3, C, 0, NO_KID)[4:], now,
         op=3, xuid=C, answer=0, kid=NO_KID.hex())
    now += 0.25
    group = ((B, kid_a), (C, kid_a))
    step_group("game_invite", mm.FRIEND_OP,
               [mm.FRIEND_OP_BODY.pack(0, 4, xuid, 0, kid)[4:] for xuid, kid in group], now,
               op=4, xuids=[B, C], kid=kid_a.hex())
    now += 0.25
    step_group("revoke_invite", mm.FRIEND_OP,
               [mm.FRIEND_OP_BODY.pack(0, 5, xuid, 0, kid)[4:] for xuid, kid in group], now,
               op=5, xuids=[B, C], kid=kid_a.hex())
    now += 0.25
    step("answer_invite", mm.FRIEND_OP, mm.FRIEND_OP_BODY.pack(0, 6, B, 1, b_kid)[4:], now,
         op=6, xuid=B, answer=1, kid=b_kid.hex())
    now += 0.25
    step("mutes", mm.MUTES, mm.MUTES_BODY.pack(0)[4:], now)
    now += 0.25
    step("feedback", mm.FEEDBACK, mm.FEEDBACK_BODY.pack(0, C, 1)[4:], now, xuid=C, type=1)
    now += 0.25
    step("stat_write", mm.STAT_WRITE,
         mm.STAT_WRITE_BODY.pack(0, 1, me, 2)[4:] + mm.STAT_ITEM.pack(1, 1, 100) + mm.STAT_ITEM.pack(2, 1, 5),
         now, board=1, xuid=me, stats=[[1, 1, 100], [2, 1, 5]])
    now += 0.25
    step("stat_read", mm.STAT_READ,
         mm.STAT_READ_BODY.pack(0, 1, 2)[4:] + struct.pack(">QQ", me, C), now,
         board=1, xuids=[me, C], board_total=2)
    now += 0.25
    step("leaders", mm.LEADERS, mm.LEADERS_BODY.pack(0, 1, 0, 1, 10)[4:], now,
         board=1, pivot=0, first=1, count=10, board_total=2)
    now += 0.25
    # Group 7: a write of its 61 entries (ids 0..59 and the score -2), then a
    # read and a leaderboard row of all 61 stored stats.
    group7 = group_7_stats()
    step("stat_write_group7", mm.STAT_WRITE,
         mm.STAT_WRITE_BODY.pack(0, 7, me, len(group7))[4:] + b"".join(mm.STAT_ITEM.pack(*stat) for stat in group7),
         now, board=7, xuid=me, stats=[list(stat) for stat in group7])
    now += 0.25
    step("stat_read_group7", mm.STAT_READ,
         mm.STAT_READ_BODY.pack(0, 7, 1)[4:] + struct.pack(">Q", me), now,
         board=7, xuids=[me], board_total=1)
    now += 0.25
    step("leaders_group7", mm.LEADERS, mm.LEADERS_BODY.pack(0, 7, 0, 1, 4)[4:], now,
         board=7, pivot=0, first=1, count=4, board_total=1)
    now += 0.25
    step("session_delete", mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(0, kid_a)[4:], now, kid=kid_a.hex())
    now += 0.25
    pushed = server.push(me, 1, B, NO_KID, now)  # a friend changed: the client asks again
    steps.append({"call": "push", "kind": mm.PUSH, "requests": [],
                  "answers": [packet.hex() for packet, to in pushed if to == A_AT]})
    return {"protocol": 2, "identity": identity, "nonce": (mm.endpoint(A_AT) + b"\0\0").hex(),
            "digest": BUILD.decode(), "gamertag": VECTOR_GAMERTAG.decode(), "steps": steps}


def c_strings(source, name):
    """The string literals of a C array named name, adjacent literals joined."""
    body = re.search(r"\b" + name + r"\[\]\s*=\s*\{(.*?)\};", source, re.S).group(1)
    return ast.literal_eval("[" + re.sub(r'"((?:[^"\\]|\\.)*)"', r'b"\1"', body) + "]")


def ask_cookie(family, server):
    """Sends a CHALLENGE with no cookie from a new socket and returns the kind of the answer, or None."""
    with socket.socket(family, socket.SOCK_DGRAM) as client:
        client.settimeout(0.2)
        packet = live(mm.CHALLENGE, challenge_body())
        for _ in range(25):  # until the server is up
            client.sendto(packet, server)
            try:
                return client.recvfrom(2048)[0][5]
            except ConnectionResetError:
                time.sleep(0.02)  # Windows reports an unbound loopback port at once, without waiting out the timeout
            except TimeoutError:
                pass
    return None


class EventLogTest(unittest.TestCase):
    """Per-event Live logging: lifecycle coverage, deduplication, levels and no public IP leaks."""

    def setUp(self):
        self.serial = 0
        self.request = 0
        self.events = []
        self.server = mm.Matchmaker(random_bytes=self.random, log=self.events.append, log_level="info")

    def random(self, count):
        self.serial += 1
        return bytes((self.serial * 37 + i) & 0xff for i in range(count))

    def next_request(self):
        self.request += 1
        return self.request

    def send(self, data, sender, now, sock_nonce=None):
        sock_nonce = nonce(sender) if sock_nonce is None else sock_nonce
        cookie = self.server.cookie(sender, int(now // mm.COOKIE_SECONDS))
        packet = data[:6] + sock_nonce + cookie + data[mm.ASKED:]
        return self.server.handle(packet, sender, now)

    def logon(self, sender=A_AT, xuid=A, tag=b"KASUMI", now=0.0, state=0, kid=NO_KID,
              digest=BUILD, sock_nonce=None):
        req = self.next_request()
        ans = self.send(live(mm.CHALLENGE, challenge_body(req, xuid)), sender, now, sock_nonce)
        _, known, issued = mm.NONCE_BODY.unpack(ans[0][0][mm.ASKED - mm.TOKEN:])
        ans = self.send(live(mm.LOGON, logon_body(req, xuid, PROOFS[xuid], digest, TITLE, state, kid, tag,
                                                  issued if known else None)), sender, now, sock_nonce)
        return mm.LOGGED_BODY.unpack(ans[0][0][mm.ASKED - mm.TOKEN:])

    def put(self, sender=A_AT, now=0.0, kid=NO_KID, slots=(1, 7, 0, 0), attrs=b"\x01\x02"):
        req = self.next_request()
        ans = self.send(live(mm.SESSION_PUT, put_body(req, kid, slots, attrs)), sender, now)
        return mm.SESSION_OK_BODY.unpack(ans[0][0][mm.ASKED - mm.TOKEN:])

    def test_invalid_log_level_is_rejected(self):
        with self.assertRaises(ValueError):
            mm.Matchmaker(log=self.events.append, log_level="verbose")

    def test_log_level_none_emits_nothing(self):
        self.server = mm.Matchmaker(random_bytes=self.random, log=self.events.append, log_level="none")
        self.logon(A_AT, A, b"KASUMI", now=0.0)
        self.put(A_AT, now=1.0)
        self.assertEqual(self.events, [])

    def test_logon_heartbeat_rebind_and_logoff_lifecycle(self):
        self.logon(A_AT, A, b"KASUMI", now=0.0)
        self.assertEqual(self.events, [f"live event: logon KASUMI(10.1.0.1) new=1 build={BUILD[:8].decode()}"])
        self.events.clear()

        # Steady-state 5 s heartbeat produces no info event.
        self.logon(A_AT, A, b"KASUMI", now=5.0)
        self.assertEqual(self.events, [])

        # Same socket nonce from a new public port logs NAT rebind, never the public IP or port.
        moved = (A_AT[0], 55555)
        self.logon(moved, A, b"KASUMI", now=10.0, sock_nonce=nonce(A_AT))
        self.assertEqual(self.events, ["live event: logon KASUMI(10.1.0.1) reason=nat-rebind"])
        self.events.clear()

        # Explicit logoff logs reason=explicit.
        self.send(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), NO_KID)),
                  moved, now=12.0, sock_nonce=nonce(A_AT))
        self.assertEqual(self.events, ["live event: logoff KASUMI(10.1.0.1) reason=explicit"])
        self.events.clear()

        # Returning logon, then timeout in sweep().
        self.logon(A_AT, A, b"KASUMI", now=15.0)
        self.assertEqual(self.events, [f"live event: logon KASUMI(10.1.0.1) build={BUILD[:8].decode()}"])
        self.events.clear()
        self.server.sweep(15.0 + mm.LIVE_SECONDS + 1.0)
        self.assertEqual(self.events, ["live event: logoff KASUMI(10.1.0.1) reason=timeout"])

    def test_build_digest_is_logged_without_control_bytes(self):
        self.assertEqual(self.server.build_short(b"ab\ncd\x1b[\x00tail"), "abcd[")
        self.assertEqual(self.server.build_short(b"\n" * 8 + b"x"), "0a" * 8)

    def test_logon_refusals_are_logged(self):
        # LOGON without CHALLENGE: anyone can send it, so it is logged only at debug.
        self.send(live(mm.LOGON, logon_body(self.next_request(), A, PROOF)), A_AT, now=0.0)
        self.assertEqual(self.events, [])
        self.server.log_level = mm.LOG_DEBUG
        self.send(live(mm.LOGON, logon_body(self.next_request(), A, PROOF)), A_AT, now=0.0)
        self.assertTrue(any("logon refused" in e and "reason=no-challenge" in e for e in self.events), self.events)
        self.server.log_level = mm.LOG_INFO
        self.events.clear()

        # Register A, then attempt logon with wrong HMAC answer.
        self.logon(A_AT, A, b"KASUMI", now=1.0)
        self.events.clear()
        req = self.next_request()
        self.send(live(mm.CHALLENGE, challenge_body(req, A)), A_AT, now=2.0)
        self.send(live(mm.LOGON, logon_body(req, A, OTHER_PROOF, nonce=bytes(16))), A_AT, now=2.0)
        self.assertEqual(self.events, ["live event: logon refused KASUMI(10.1.0.1) hr=0x80070005 reason=bad-answer"])

    def test_session_members_connect_and_single_relay_event(self):
        ina_a = self.logon(A_AT, A, b"KASUMI", now=0.0)[2]
        ina_b = self.logon(B_AT, B, b"AYANE", now=0.0)[2]
        self.events.clear()

        _, _, kid, _ = self.put(A_AT, now=1.0, slots=(1, 7, 0, 0), attrs=b"\x01\x02")
        # Identical update is silent at info; slot change is logged.
        self.put(A_AT, now=2.0, kid=kid, slots=(1, 7, 0, 0), attrs=b"\x01\x02")
        self.put(A_AT, now=3.0, kid=kid, slots=(2, 6, 0, 0), attrs=b"\x01\x02")

        # Members diff logs joins and leaves, and ignores unchanged repeats.
        body = mm.MEMBERS_BODY.pack(self.next_request(), kid, 2) + struct.pack(">2Q", A, B)
        self.send(live(mm.MEMBERS, body), A_AT, now=4.0)
        body_repeat = mm.MEMBERS_BODY.pack(self.next_request(), kid, 2) + struct.pack(">2Q", A, B)
        self.send(live(mm.MEMBERS, body_repeat), A_AT, now=5.0)
        body_left = mm.MEMBERS_BODY.pack(self.next_request(), kid, 1) + struct.pack(">Q", A)
        self.send(live(mm.MEMBERS, body_left), A_AT, now=6.0)

        # B connects to host A, then A connects back (met), then repeat is silent at info.
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, now=7.0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, now=8.0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, now=9.0)

        # Multiple relayed packets emit relay active only once for the pair.
        for step in range(3):
            self.send(live_relaying(ina_b, ina=ina_a, payload=b"pads"), A_AT, now=10.0 + step * 0.1)

        # Host deletes the session.
        self.send(live(mm.SESSION_DEL, mm.SESSION_DEL_BODY.pack(self.next_request(), kid)), A_AT, now=11.0)

        self.assertEqual(self.events, [
            f"live event: session create kid={kid.hex()} host=KASUMI(10.1.0.1) slots=1/7/0/0 build={BUILD[:8].decode()}",
            f"live event: session update kid={kid.hex()} host=KASUMI(10.1.0.1) slots=2/6/0/0",
            f"live event: session members kid={kid.hex()} host=KASUMI(10.1.0.1) count=2 +AYANE(10.1.0.2),KASUMI(10.1.0.1)",
            f"live event: session members kid={kid.hex()} host=KASUMI(10.1.0.1) count=1 -AYANE(10.1.0.2)",
            "live event: connect AYANE(10.1.0.2) -> KASUMI(10.1.0.1) mode=direct reason=host",
            "live event: connect KASUMI(10.1.0.1) -> AYANE(10.1.0.2) mode=direct reason=met",
            "live event: relay active KASUMI(10.1.0.1) -> AYANE(10.1.0.2)",
            f"live event: session delete kid={kid.hex()} host=KASUMI(10.1.0.1) members=1",
        ])

    def test_connect_refusals_and_rate_limit_deduplication(self):
        ina_a = self.logon(A_AT, A, b"KASUMI", now=0.0)[2]
        ina_b = self.logon(B_AT, B, b"AYANE", now=0.0)[2]
        self.logon(C_AT, C, b"HAYATE", now=0.0, digest=OTHER_BUILD)
        ina_c = mm.ina_bytes(self.server.accounts[C].ina)
        self.events.clear()

        # B is neither host nor sibling.
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_b)), A_AT, now=1.0)
        # C is on another build.
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_c)), A_AT, now=1.0)
        # Unknown virtual INA.
        self.send(live(mm.CONNECT, connect_body(self.next_request(), 0x0a010099)), A_AT, now=1.0)
        self.assertEqual(self.events, [
            "live event: connect refused KASUMI(10.1.0.1) -> AYANE(10.1.0.2) reason=not-host-or-sibling",
            "live event: connect refused KASUMI(10.1.0.1) -> HAYATE(10.1.0.3) reason=build-mismatch",
            "live event: connect refused KASUMI(10.1.0.1) -> 10.1.0.153 reason=unknown-target",
        ])
        self.events.clear()

        # Exceeding LIVE_PER_SECOND many times logs only one rate-limit line in the window.
        for _ in range(mm.LIVE_PER_SECOND + 10):
            self.send(live(mm.SEARCH, search_body(self.next_request())), A_AT, now=2.0)
        cap_lines = [e for e in self.events if "rate limit kind=live" in e]
        self.assertEqual(cap_lines, ["live event: rate limit kind=live KASUMI(10.1.0.1)"])
        self.assertNotIn(A_AT[0], cap_lines[0])
        self.assertNotIn(str(A_AT[1]), cap_lines[0])

    def test_debug_level_and_privacy_never_leaks_public_endpoints(self):
        self.server = mm.Matchmaker(random_bytes=self.random, log=self.events.append, log_level="debug")
        ina_a = self.logon(A_AT, A, b"KASUMI", now=0.0)[2]
        ina_b = self.logon(B_AT, B, b"AYANE", now=0.0)[2]
        _, _, kid, _ = self.put(A_AT, now=1.0, slots=(1, 7, 0, 0), attrs=b"\x01\x02")
        self.send(live(mm.SEARCH, search_body(self.next_request())), B_AT, now=2.0)
        self.send(live(mm.FIND, find_body(self.next_request(), kid)), B_AT, now=2.0)
        self.send(live(mm.STAT_WRITE, write_body(self.next_request(), 1, A)), A_AT, now=2.0)
        self.send(live(mm.STAT_READ, read_body(self.next_request(), 1, (A,))), A_AT, now=2.0)
        self.send(live(mm.LEADERS, leaders_body(self.next_request(), 1)), A_AT, now=2.0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, now=3.0)
        self.send(live(mm.CONNECT, connect_body(self.next_request(), ina_a)), B_AT, now=3.5)
        self.send(live_relaying(ina_a, ina=ina_b, payload=b"pads"), B_AT, now=4.0)
        self.server.sweep(4.0 + mm.PAIR_SECONDS + 1.0)

        joined = "\n".join(self.events)
        for expected in ("search AYANE(10.1.0.2)", "find AYANE(10.1.0.2)", "stat write KASUMI(10.1.0.1)",
                         "stat read KASUMI(10.1.0.1)", "leaders KASUMI(10.1.0.1)",
                         "connect repeat AYANE(10.1.0.2)", "pair expired"):
            self.assertIn(expected, joined)
        for secret in (A_AT[0], B_AT[0], C_AT[0], str(A_AT[1]), str(B_AT[1]), str(C_AT[1]),
                       PROOF.hex(), OTHER_PROOF.hex()):
            self.assertNotIn(secret, joined)


class ServeTest(unittest.TestCase):
    def serving(self, address, check):
        """Runs check(port) in a thread against serve(address) on a free port."""
        with socket.socket(socket.AF_INET6 if ":" in (address or "::") else socket.AF_INET,
                           socket.SOCK_DGRAM) as probe:
            probe.bind((address or "::", 0))
            port = probe.getsockname()[1]

        async def run():
            server = asyncio.create_task(mm.serve(address, port, False, 0))
            try:
                return await asyncio.to_thread(check, port)
            finally:
                server.cancel()
                with contextlib.suppress(asyncio.CancelledError):
                    await server

        with contextlib.redirect_stdout(io.StringIO()):
            return asyncio.run(run())

    def test_the_default_address_serves_ipv4_and_ipv6_clients(self):
        if not socket.has_ipv6:
            self.skipTest("no IPv6")
        try:
            mm.bind_udp("::", 0, dual_stack=True).close()
            mm.bind_udp("::1", 0).close()
        except OSError:
            self.skipTest("no dual-stack IPv6 loopback")
        kinds = self.serving(None, lambda port: (ask_cookie(socket.AF_INET, ("127.0.0.1", port)),
                                                 ask_cookie(socket.AF_INET6, ("::1", port))))
        self.assertEqual(kinds, (mm.COOKIE, mm.COOKIE))

    def test_an_ipv6_loopback_address_serves_ipv6_clients(self):
        try:
            mm.bind_udp("::1", 0).close()
        except OSError:
            self.skipTest("no IPv6 loopback")
        self.assertEqual(self.serving("::1", lambda port: ask_cookie(socket.AF_INET6, ("::1", port))), mm.COOKIE)

    def test_an_ipv4_address_serves_ipv4_clients(self):
        self.assertEqual(self.serving("127.0.0.1", lambda port: ask_cookie(socket.AF_INET, ("127.0.0.1", port))),
                         mm.COOKIE)

    def test_scoped_ipv6_senders_are_dropped(self):
        async def run():
            protocol = mm.Server(mm.Matchmaker(), dual_stack=True)
            sent = []
            protocol.connection_made(mock.Mock(sendto=lambda packet, target: sent.append((packet, target))))
            packet = mm.header(mm.CHALLENGE) + bytes(2 * mm.TOKEN) + mm.CHALLENGE_BODY.pack(1, A)
            protocol.datagram_received(packet, ("fe80::1", 47701, 0, 2))
            protocol.datagram_received(packet, ("fe80::1%eth0", 47701, 0, 0))
            self.assertEqual(sent, [])

        asyncio.run(run())

    def test_the_socket_buffers_are_raised_and_a_refusal_is_no_error(self):
        raised, setsockopt = [], socket.socket.setsockopt

        def refusing(sock, level, option, value, *rest):
            if level == socket.SOL_SOCKET and option in (socket.SO_RCVBUF, socket.SO_SNDBUF):
                raised.append((option, value))
                raise OSError("capped")
            return setsockopt(sock, level, option, value, *rest)

        async def run():
            server = asyncio.create_task(mm.serve("127.0.0.1", 0, False, 0))
            for _ in range(500):
                if len(raised) == 2 or server.done():
                    break
                await asyncio.sleep(0.01)
            self.assertFalse(server.done())  # still serving
            server.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await server

        with mock.patch.object(socket.socket, "setsockopt", refusing), contextlib.redirect_stdout(io.StringIO()):
            asyncio.run(run())
        self.assertEqual(raised, [(socket.SO_RCVBUF, 2 << 20), (socket.SO_SNDBUF, 2 << 20)])

    def test_sigterm_ends_serving_and_saves_a_changed_store(self):
        made, real = [], mm.Matchmaker

        def making(*args, **kwargs):
            made.append(real(*args, **kwargs))
            return made[-1]

        async def run(path):
            loop, handlers = asyncio.get_running_loop(), {}
            # The handlers are kept, not installed, so this runs on Windows and sends no real signal.
            loop.add_signal_handler = lambda signum, callback: handlers.__setitem__(signum, callback)
            loop.remove_signal_handler = handlers.pop
            server = asyncio.create_task(mm.serve("127.0.0.1", 0, False, 0, store=path))
            for _ in range(500):
                if mm.signal.SIGTERM in handlers or server.done():
                    break
                await asyncio.sleep(0.01)
            made[0].add_account(mm.Account(A, bytes(32), b"KASUMI", TITLE))
            made[0].dirty = True
            handlers[mm.signal.SIGTERM]()
            await asyncio.wait_for(server, 5)  # returns: no cancel, no error
            self.assertEqual(handlers, {})

        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "live.json")
            with mock.patch.object(mm, "Matchmaker", making), contextlib.redirect_stdout(io.StringIO()):
                asyncio.run(run(path))
            self.assertFalse(made[0].dirty)
            self.assertEqual([account.xuid for account in real(store=path).accounts.values()], [A])


class NameCheckTest(unittest.TestCase):
    """The server's name check against the runner's (netplay_names.c) and its test's names."""

    def setUp(self):
        runtime = Path(__file__).resolve().parent.parent / "recomp-runtime"
        self.names = (runtime / "netplay_names.c").read_text(encoding="utf-8")
        self.test = (runtime / "netplay_test.c").read_text(encoding="utf-8")

    def test_the_lists_match_netplay_names(self):
        for name, ours in (("anywhere", mm.NAMES_ANYWHERE), ("whole", mm.NAMES_WHOLE), ("codes", mm.NAMES_CODES)):
            self.assertEqual([term.decode() for term in c_strings(self.names, name)], list(ours), name)
        self.assertIn('from[] = "0134579@$!", to[] = "oieastgasi"', self.names)

    def test_the_names_netplay_test_allows_and_bans(self):
        for name in c_strings(self.test, "allowed"):
            self.assertFalse(mm.name_banned(name), name)
        for name in c_strings(self.test, "banned"):
            self.assertTrue(mm.name_banned(name), name)
        self.assertTrue(mm.name_banned(b"a" * 299))  # too long to check

    def test_the_compiled_check_matches_the_run_by_run_one(self):
        def run_length(text, at):
            end = at
            while end < len(text) and text[end] == text[at]:
                end += 1
            return end - at

        def runs_at(text, at, term):
            t = 0
            while t < len(term):
                if at >= len(text) or text[at] != term[t]:
                    return None
                want, have = run_length(term, t), run_length(text, at)
                if have < want:
                    return None
                t, at = t + want, at + have
            return at

        def word_banned(word):
            for term in mm.NAMES_WHOLE:
                end = runs_at(word, 0, term)
                if end is not None and (end == len(word) or
                                        (word[end] == "s" and end + run_length(word, end) == len(word))):
                    return True
            return False

        def reference(name):  # the check as netplay_names.c reads, one run at a time
            text = name.decode("latin-1")
            code = "".join(c.lower() for c in text if c.isascii() and c.isalnum())
            if len(text) > mm.MAX_NAME or any(term in code for term in mm.NAMES_CODES):
                return True
            for leet in (False, True):
                mapped = text.translate(mm.NAME_LEET) if leet else text
                letters = "".join(c.lower() if c.isascii() and c.isalpha() else " " for c in mapped)
                if any(word_banned(word) for word in letters.split()) or word_banned(letters.replace(" ", "")):
                    return True
                joined = letters.replace(" ", "")
                at = 0
                while at < len(joined):
                    if any(runs_at(joined, at, term) is not None for term in mm.NAMES_ANYWHERE):
                        return True
                    at += run_length(joined, at)
            return False

        import random
        rng = random.Random(2)
        terms = mm.NAMES_ANYWHERE + mm.NAMES_WHOLE + mm.NAMES_CODES
        # Latin-1 letters and digits (\xe9, \xaa, \xb2) are not ASCII ones: they split words and codes.
        pieces = [b"s", b"S", b" ", b".", b"\xe9", b"\xaa", b"\xb2", b"0", b"1", b"3", b"4", b"8", b"@", b"$", b"!",
                  b"a", b"g", b"n", b"o", b"x"] + [term.encode() for term in terms]
        names = [term.encode() for term in terms] + [b"a" * 256, b"a" * 257]
        for _ in range(4000):
            name = b"".join(rng.choice(pieces) for _ in range(rng.randint(0, 6)))
            name = name.upper() if rng.random() < 0.2 else name
            # Doubled or cut letters test the runs; a cut term must not match.
            name = bytes(c for c in name for _ in range(rng.choice((1, 1, 1, 2)))) if rng.random() < 0.3 else name
            if name and rng.random() < 0.3:
                cut = rng.randrange(len(name))
                name = name[:cut] + name[cut + 1:]
            names.append(name)
        for name in names:
            self.assertEqual(mm.name_banned(name), reference(name), name)
        self.assertGreater(sum(map(mm.name_banned, names)), 100)
        self.assertGreater(sum(not mm.name_banned(name) for name in names), 100)

    def test_the_chat_messages_netplay_test_allows_and_bans(self):
        for message in c_strings(self.test, "chat_allowed"):
            self.assertFalse(mm.chat_banned(message), message)
        for message in c_strings(self.test, "chat_banned"):
            self.assertTrue(mm.chat_banned(message), message)
        self.assertTrue(mm.chat_banned(b"a" * 299))  # too long to check


class LiveVectorTest(unittest.TestCase):
    """The file both tool tests read: tools/live_vectors.json."""

    def test_the_shared_vectors_are_this_server_and_this_client(self):
        path = Path(__file__).with_name("live_vectors.json")
        committed = json.loads(path.read_text(encoding="utf-8"))
        self.assertEqual(live_vectors(), committed)  # regenerate the file after a protocol change



if __name__ == "__main__":
    unittest.main()