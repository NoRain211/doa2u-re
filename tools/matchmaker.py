#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""UDP service for the port's Xbox Live, kinds 12 and up.

Accounts that log on by answering a challenge (an HMAC, or an Ed25519 signature that leaves the server only
the account's public key), session listings, friends, invites, mutes, feedback and
stats, and the relay two paired players use when punching fails. One UDP port,
no external service, everything in memory. docs/matchmaking.md describes the
packets. --store keeps accounts and what belongs to them in one JSON file;
without it they last as long as the process.
"""
import argparse
import asyncio
import hashlib
import hmac
import itertools
import math
import os
import re
import signal
import socket
import struct
import sys
import time

import ed25519
import matchmaker_store
import matchmaker_tv
from matchmaker_store import (  # noqa: F401  BAD_ENTRY, STORE_VERSION, WALL_EPOCH, sync_folder: re-exported
    BAD_ENTRY, STORE_SECONDS, STORE_VERSION, WALL_EPOCH, sync_folder, write_document)
from matchmaker_tv import (  # noqa: F401  re-exported for callers and test_matchmaker.py
    MatchmakerTv, TV_ACCEPT_SECONDS, TV_ACTION_LEAVE, TV_ACTION_WAITLIST_ACCEPT, TV_ACTION_WAITLIST_JOIN,
    TV_ACTION_WAITLIST_LEAVE, TV_ACTION_WATCH, TV_CHECKS, TV_EVENT_CLOSED, TV_EVENT_OFFER_EXPIRED,
    TV_EVENT_SLOT_OFFER, TV_EVENT_VIEWERS, TV_FLAG_IN_FIGHT, TV_FLAG_RESERVED, TV_FRAME, TV_FRAME_FIRST,
    TV_FRAME_HEAD, TV_LIST, TV_LIST_BODY, TV_LOBBY_STATE, TV_LOBBY_STATE_HEAD, TV_MAX_PAYLOAD,
    TV_MAX_PLAYERS, TV_MAX_SETTINGS, TV_MAX_SPECTATORS, TV_MAX_SPECTATORS_GLOBAL, TV_NOTIFY,
    TV_NOTIFY_BODY, TV_OFFER_SECONDS, TV_PLAYER_ENTRY, TV_PUBLISH, TV_PUBLISH_HEAD, TV_PUBLISH_PER_SECOND,
    TV_PUBLISHER_SILENT, TV_ROW, TV_ROW_BODY, TV_ROW_HEAD, TV_SPECTATORS_PER_ADDRESS, TV_STATE,
    TV_STATE_HEAD, TV_STATUS, TV_STATUS_BODY, TV_STATUS_CLOSED, TV_STREAM_END, TV_STREAM_FRAME,
    TV_STREAM_HEADER, TV_WATCH, TV_WATCH_BODY, TvSession)

MAGIC = b"D2MM"
VERSION = 2
# 1 to 8 and 11 were the Versus room protocol; their numbers stay unused.
RELAY, COOKIE = 9, 10  # the server forwards a paired player's packet, or hands out its cookie
TOKEN = 8  # a client's nonce and the server's cookie
ASKED = 6 + 2 * TOKEN  # where a request's body starts, after the nonce and cookie
COOKIE_SECONDS = 60  # a cookie lasts this epoch and the next
DIGEST = 64  # the build's hex SHA-256; Live sessions only meet the same build
PAIR_SECONDS = 600.0  # a pair's relay lasts this long after its last packet
CONNECTS_PER_SECOND = 10  # per address; a client repeats CONNECT until it hears
RELAY_PER_SECOND = 250  # per direction: 60 frames a second, plus repeats while waiting for the other player
RELAY_PER_ADDRESS = 2 * RELAY_PER_SECOND  # a second, so one address cannot relay through every pair it makes
PAIRS_PER_ADDRESS = 16  # each lasts PAIR_SECONDS; without a cap one address adds 10 a second
MAX_RELAY = 1200

# The Live kinds. Big endian, like the relay's.
(LOGON, LOGGED, SESSION_PUT, SESSION_OK, SESSION_DEL, SEARCH, RESULT, FIND, CONNECT, LPEER, FRIENDS,
 FRIEND, FRIEND_OP, DONE, PUSH, MUTES, MUTELIST, FEEDBACK, STAT_WRITE, STAT_READ, STATROW, LEADERS) = range(12, 34)
READ_ONLY_KINDS = frozenset((SEARCH, FIND, FRIENDS, MUTES, STAT_READ, LEADERS))  # change nothing, so a drop is safe
LIVE_RELAY = 34  # either player of a Live pair: destination virtual address, then one guest datagram
CHALLENGE, NONCE = 35, 36  # before every LOGON: the server's nonce, which the LOGON answers
MEMBERS = 37  # a host's list of who its game let into its session; nothing answers it
LAN_ENDPOINT = 38  # a client's own LAN address and port, for players behind its public address; nothing answers it
# A search-time QoS probe or its answer, through the server: the target's virtual address, then the 5-byte body
# live_transport.c sends as GUEST_QOS. Like LIVE_RELAY it has no request id and is never cached.
SEARCH_QOS = 39
LPEER6 = 40  # LPEER for a pair with an IPv6 player; an all-IPv4 pair still gets LPEER
# The Ed25519 logon: CHALLENGE's nonce signed with the server's key, then a LOGON signed with the
# account's (or ED_UPGRADE to convert an existing HMAC account in place, keeping its XUID, friends
# and stats). A logged-on account's HEARTBEAT is then taken from its own socket without a signature.
ED_CHALLENGE, ED_NONCE, ED_LOGON, HEARTBEAT, ED_UPGRADE = 41, 42, 43, 44, 45
ED_STATUS_NEW, ED_STATUS_KNOWN, ED_STATUS_UPGRADE = 0, 1, 2
ED_PER_SECOND = 10  # Ed25519 signs and checks per IPv4 or IPv6 /48 between sweeps; a logon takes two
ED_GLOBAL_PER_SECOND = 40  # Ed25519 signs and checks across the whole server per second
ED_NONCE_LABEL = b"doa2u-nonce"  # what an ED_NONCE's signature covers first
ED_XUID_PREFIX = b"doa2u-ed25519-xuid"  # domain separator for Ed25519 XUIDs vs HMAC proofs
CHAT, CHAT_MSG = 46, 47  # session text chat request (client -> server) and broadcast (server -> session members)
MAX_CHAT = 180  # max UTF-8/ASCII bytes of one chat message
CHAT_PER_WINDOW = 5  # max chat messages per account in CHAT_WINDOW_SECONDS
CHAT_WINDOW_SECONDS = 5.0
MAX_PACKET = 1200  # every Live packet, both ways, except a LIVE_RELAY's larger body
XUID_TYPE = 0x0009  # the XUID's type field; the rest is the first six bytes of the proof's hash
LIVE_SECONDS = 20.0  # LOGON is the heartbeat every 5 s; this long silent is offline
CHALLENGE_BYTES = 16
CHALLENGE_SECONDS = 10.0  # a LOGON answers within a round trip, and its client gives up after 5 s
RTT_SAMPLES = 5  # heartbeat round trips an account keeps, whose median search uses
MAX_CHALLENGES = 3 * 4096  # nonces not yet ended, two a player from heartbeats; past it the oldest makes room
CHALLENGES_PER_ADDRESS = 32  # and from one address, whose own oldest makes room
CACHE_SECONDS = 60.0  # a repeated request gets its first answer again, for this long
MAX_CACHE = 2048  # cached answers in all
MAX_CACHE_BYTES = 16 * 1024 * 1024  # and their bytes: 2,048 full 100-row reads would be 150 MiB
CACHE_PER_ADDRESS = 64  # and from one address, past which answers simply are not kept
MET_SECONDS = 6 * 3600.0  # both players CONNECTing lets each write the other's stats for this long
MAX_ACCOUNTS = 4096
MAX_SESSIONS = 4096
SESSIONS_PER_ACCOUNT = 4
ACCOUNTS_PER_ADDRESS = 4  # new XUIDs a minute; each keeps a gamertag
ACCOUNTS_PER_DAY = 16  # and a day, so one address takes 256 days to fill MAX_ACCOUNTS
MAX_ATTRIBUTES = 0x2a0  # what XOnlineMatchSearchParse writes into a search record
MAX_FILTERS = 512
# The seven search slots match these offsets in a session's 27-attribute blob,
# which the guest packs from g_session_attributes (0xf24918) and parses with
# the 27-entry spec at g_match_search_attr_specs (0x7bfd00): the mode, the
# create page's first two settings, the rank points pair
# (highest, then lowest) and the voice and language settings. Values are the
# guest's little-endian 8-byte integers. live_join_setup_enter 0x2ab840 feeds
# the same slots into the create page, and online_search_filter_results 0x2a4740
# checks the last four against the searcher's grade, voice state and language.
SEARCH_SLOT = (0x00, 0x08, 0x10, 0x152, 0x15a, 0x162, 0x16a)
SEARCH_RANK_MAX, SEARCH_RANK_MIN = 3, 4  # slots: the searcher's own rank range
SEARCH_ANY_VALUE = (5, 6)  # slots: a session's own 0 here means any voice or language
MAX_FRIENDS = 100  # RECOMP_LIVE_MAX_FRIENDS
MAX_MUTES = 250  # RECOMP_LIVE_MAX_MUTES
MAX_STAT_WRITE = 64  # RECOMP_LIVE_MAX_STAT_ATTRS; group 7 writes 61
MAX_STATS = 64  # kept per account and board; group 7 reads back 62
MAX_BOARDS = 48  # distinct boards an account's stats may name; DOA2U uses 0..47
MAX_FEEDBACK_KINDS = 16  # distinct feedback types one target may receive
MAX_FEEDBACK_COUNT = 1 << 20  # senders one type of one target keeps, so a flood cannot grow the store
MAX_RANKINGS = 256  # cached board rankings; the oldest makes room for a new board
EMPTY_TALLY = ([], {})  # a board with no rows, never cached, so it cannot push a real board out
MAX_READ_STATS = 100  # xuids in one STAT_READ: a full friends list (RECOMP_LIVE_MAX_FRIENDS), 831 bytes
MAX_LEADERS = 100  # RECOMP_LIVE_MAX_LEADER_ROWS
MAX_RESULTS = 25  # RECOMP_LIVE_MAX_RESULTS
INVITE_SECONDS = 600.0
REQUEST_SECONDS = 7 * 24 * 3600.0  # an unanswered friend request lasts a week
LIVE_PER_SECOND = 100  # Live packets per address between sweeps; resends every 500 ms are 2
LIVE_BYTES_PER_SECOND = 256 * 1024  # answer bytes per address between sweeps: three full 100-row group-7 reads
DATAGRAM_MAGIC = b"D2GD"  # the game's datagram, as live_transport.c wraps it
DATAGRAM_FIRST, DATAGRAM_LAST = 1, 3  # the kinds: a game datagram, a punch the transports exchange, or a QoS probe
DATAGRAM_HEAD = 11  # magic, version, 4-byte sender virtual address, 2-byte guest port
LIVE_RELAY_DESTINATION = 4  # the virtual address a LIVE_RELAY body starts with
QOS_BODY = 5  # tag u16, entry, sequence, flags; flags bit 0 marks an answer
QOS_PER_SECOND = 150  # SEARCH_QOS per address: 25 listed hosts take 5 probes each
QOS_SECONDS = 5.0  # a host may answer a probe this long after it was forwarded
MAX_QOS_PENDING = 4096  # probes waiting for their answer; past it the oldest makes room
QOS_PENDING_PER_SEARCHER = 150  # pending probes per searcher: matches QOS_PER_SECOND without filling the table
HRESULT_OK = 0
E_FAIL = 0x80004005
E_INVALIDARG = 0x80070057
E_ACCESSDENIED = 0x80070005
LOG_LEVELS = ("none", "info", "debug")
LOG_NONE, LOG_INFO, LOG_DEBUG = range(len(LOG_LEVELS))
FRIEND_ONLINE = 0x00000001
FRIEND_PLAYING = 0x00000002
FRIEND_JOINABLE = 0x00000010
FRIEND_SPECTATING = 0x00010000  # port-only flag: online in DOA TV, not occupying a lobby slot
FRIEND_SENT_INVITE = 0x04000000
FRIEND_RECEIVED_INVITE = 0x08000000
FRIEND_INVITE_ACCEPTED = 0x10000000
FRIEND_INVITE_REJECTED = 0x20000000
FRIEND_SENT_REQUEST = 0x40000000
FRIEND_RECEIVED_REQUEST = 0x80000000
PRESENCE_SESSION = 0x10  # XONLINE_NOTIFICATION's in-a-session bit

# Live bodies. Requests carry the nonce and cookie, answers only the nonce, so
# every body below starts at ASKED or at ASKED - TOKEN.
CHALLENGE_BODY = struct.Struct(">IQ")  # request, XUID
NONCE_BODY = struct.Struct(">IB16s")  # request, whether the XUID has an account, nonce
LOGON_BODY = struct.Struct(">IQ32s64sII8sB15s")  # request, XUID, answer, digest, title, presence, kid, tag length, tag
LOGON_ANSWER = slice(12, 44)  # where the answer is in a LOGON body
LOGGED_BODY = struct.Struct(">IIIB15s")  # request, hresult, virtual address, tag length, tag
ED_CHALLENGE_BODY = struct.Struct(">IQQ")  # request, Ed25519 XUID, legacy HMAC XUID (or 0)
ED_NONCE_BODY = struct.Struct(">IBQ16s32s64s")  # request, status (0 new, 1 known, 2 upgrade), XUID, nonce, server key, sig
ED_NONCE_SIGNED = struct.Struct(">IQB")  # after the label and nonce, the signature covers: request, XUID, status
# request, XUID, public key, signature, digest, title, presence, kid, tag length, tag
ED_LOGON_BODY = struct.Struct(">IQ32s64s64sII8sB15s")
ED_LOGON_SIGNATURE = slice(44, 108)  # where the signature is in an ED_LOGON body
# request, XUID, public key, signature, HMAC of old key, digest, title, presence, kid, tag length, tag
ED_UPGRADE_BODY = struct.Struct(">IQ32s64s32s64sII8sB15s")
ED_UPGRADE_SIGNATURE = slice(44, 108)  # Ed25519 signature over nonce, server key, kind, and rest (including HMAC)
ED_UPGRADE_HMAC = slice(108, 140)  # HMAC under the existing account's key, proving ownership without sending the proof
HEARTBEAT_BODY = struct.Struct(">IQI8s")  # request, XUID, presence, kid
SESSION_PUT_BODY = struct.Struct(">I8s4IH")  # request, kid, four slot counts, attribute length
SESSION_OK_BODY = struct.Struct(">II8s16s")  # request, hresult, kid, key
SESSION_DEL_BODY = struct.Struct(">I8s")
SEARCH_BODY = struct.Struct(">IIH")  # request, procedure, filter length
# XOnlineMatchSearch procedure 1 carries the game's seven OptiMatch filters, one
# 16-byte XONLINE_ATTRIBUTE each as online_match_search_start 0x29f940 builds them:
# [id][changed][8-byte value], in the guest's own little-endian order. Id 0 is an
# integer equality and 0xf00000 the wildcard it writes for a dialog's "any".
SEARCH_FILTER = struct.Struct("<IIQ")
SEARCH_FILTER_COUNT = 7
SEARCH_FILTER_BYTES = SEARCH_FILTER.size * SEARCH_FILTER_COUNT  # 112
SEARCH_PROCEDURE = 1
SEARCH_ANY_ID = 0x00f00000
FIND_BODY = struct.Struct(">I8s")
CONNECT_BODY = struct.Struct(">II")  # request, the other player's virtual address
LAN_ENDPOINT_BODY = struct.Struct(">I4sH")  # request, LAN IPv4 address, port
MEMBERS_BODY = struct.Struct(">I8sB")  # request, session id, count, then that many XUIDs
CHAT_BODY = struct.Struct(">I8sB")  # request, session id, length, then text bytes
CHAT_MSG_BODY = struct.Struct(">8sQ16sB")  # session id, sender XUID, sender gamertag, length, then text bytes
MAX_MEMBERS = 8  # g_session_players' slots
MEMBERS_XUIDS = tuple(struct.Struct(f">{count}Q") for count in range(MAX_MEMBERS + 1))
LPEER_BODY = struct.Struct(">I6s6s8sB")  # virtual address, public endpoint, LAN endpoint, pair token, relay
# virtual address, then public and LAN endpoints as family (0 none, 4, 6), 16 address bytes (IPv4 in the
# first 4) and port, then pair token, relay
LPEER6_BODY = struct.Struct(">IB16sHB16sH8sB")
RESULT_BODY = struct.Struct(">IIBB")  # request, hresult, index, total
RESULT_ROW = struct.Struct(">8s16sQ16sI4IH")  # kid, key, host XUID, host gamertag, host address, slots, attributes
FRIEND_BODY = struct.Struct(">IBBQ16sII8s")  # request, index, total, XUID, gamertag, flags, title, kid
FRIENDS_BODY = struct.Struct(">I")  # request
FRIEND_OP_BODY = struct.Struct(">IBQB8s")  # request, op, XUID, answer, kid
DONE_BODY = struct.Struct(">II")  # request, hresult
PUSH_BODY = struct.Struct(">BQ8s")  # type, XUID, kid
MUTELIST_BODY = struct.Struct(">IIB")  # request, hresult, count
MUTES_BODY = struct.Struct(">I")  # request
FEEDBACK_BODY = struct.Struct(">IQI")  # request, XUID, type
STAT_WRITE_BODY = struct.Struct(">IIQB")  # request, board, XUID, count
STAT_ITEM = struct.Struct(">HBq")  # stat id, type, value
INT64_STRUCT, DOUBLE_STRUCT = struct.Struct(">q"), struct.Struct(">d")  # a type-3 value's bits, as a double
# The offline record boards (ranking groups 2 and 3 in g_board_group 0x7bf940:
# Time Attack, the shortest victory and Survival), which the game reads its own
# row from before it uploads a record.
RECORD_BOARDS = frozenset({7, 8} | set(range(15, 31)))
# The character usage and win rate pages (ranking subs 5 and 6 of group 0, 7
# and 8 of group 1) read only rank 1 of boards 31-34 and 39-42
# (live_ranking_page_decode_rows 0x2b6740). On Live an admin page summed every
# player's row of 35-38 and 43-46 into them (live_ranking_page_update
# 0x2b7110), so the server builds that row itself on each read.
SUMMED_BOARDS = {31: 35, 32: 36, 33: 37, 34: 38, 39: 43, 40: 44, 41: 45, 42: 46}
SUMMED_STATS = 30  # 0..14 the times each character was picked, 15..29 its wins
# One row's count at most, so one account cannot pin a total at 0x7FFFFFFF. Rows are
# client-written counters, so an account can still outweigh honest rows up to this cap.
SUMMED_ROW_CAP = 0xFFFF
STAT_DATE = 30  # the summed row's date, packed as (year<<16 | month<<8 | day)<<32 | hour<<16 | minute
STAT_RATING = 0xFFFE  # -2, XONLINE_STAT_RATING: the score a board ranks by (ranking_write_stats_board 0x297e60)
STAT_READ_BODY = struct.Struct(">IIB")  # request, board, count
STATROW_BODY = struct.Struct(">IIBBIQ16sIB")  # request, hresult, index, total, board total, XUID, gamertag, rank, count
LEADERS_BODY = struct.Struct(">IIQIB")  # request, board, pivot XUID, first rank, count
# One MUTELIST packet carries this many: 1,200 bytes less the header, nonce and count.
MAX_MUTELIST = (MAX_PACKET - (ASKED - TOKEN) - MUTELIST_BODY.size) // 8


def header(kind):
    return MAGIC + bytes((VERSION, kind))


RELAY_HEAD = header(RELAY)
COOKIE_HEAD, NONCE_HEAD, LOGGED_HEAD, SESSION_OK_HEAD = header(COOKIE), header(NONCE), header(LOGGED), header(SESSION_OK)
DONE_HEAD, RESULT_HEAD, LPEER_HEAD, FRIEND_HEAD = header(DONE), header(RESULT), header(LPEER), header(FRIEND)
PUSH_HEAD, MUTELIST_HEAD, STATROW_HEAD = header(PUSH), header(MUTELIST), header(STATROW)
SEARCH_QOS_HEAD = header(SEARCH_QOS)
LPEER6_HEAD = header(LPEER6)
ED_NONCE_HEAD = header(ED_NONCE)


def pair_key(first, second):
    """The key of an unordered XUID pair in live_pairs, without allocating a set."""
    return (first, second) if first < second else (second, first)


def ipv6(address):
    return ":" in address[0]


def ipv6_bytes(host):
    return socket.inet_pton(socket.AF_INET6, host.split("%", 1)[0])  # a link-local scope is not address


def endpoint(address):
    """An address and port in network order: 6 bytes for IPv4, 18 for IPv6."""
    if ipv6(address):
        return ipv6_bytes(address[0]) + struct.pack(">H", address[1])
    return socket.inet_aton(address[0]) + struct.pack(">H", address[1])


def normalize_sender(sender):
    """(host, port) from a socket's 2- or 4-tuple; an IPv4 client on a dual-stack socket
    (::ffff:a.b.c.d) is plain IPv4, as it would be on an IPv4 socket."""
    host = sender[0]
    if host.startswith("::ffff:") and "." in host:
        host = host[7:]
    return host, sender[1]


def source(sender):
    """What per-address traffic caps count: an IPv4 address, or an IPv6 address's /64,
    which one host is commonly given whole."""
    host = sender[0]
    return ipv6_bytes(host)[:8] if ":" in host else host


def account_source(sender):
    """What account-creation and Ed25519 caps count: an IPv4 address, or an IPv6 /48,
    which is a typical residential/site allocation."""
    host = sender[0]
    return ipv6_bytes(host)[:6] if ":" in host else host


def lan_ipv4_ok(address):
    """True for a 4-byte IPv4 address usable on a local network: RFC 1918, CGNAT (100.64/10) or link-local."""
    first, second = address[0], address[1]
    return (first == 10 or (first == 172 and 16 <= second <= 31) or (first == 192 and second == 168) or
            (first == 100 and 64 <= second <= 127) or (first == 169 and second == 254))


def cgnat_ipv4(host):
    """True when an observed IPv4 address is in RFC 6598 CGNAT (100.64.0.0/10)."""
    raw = socket.inet_aton(host)
    return raw[0] == 100 and 64 <= raw[1] <= 127


def over(counts, address, cap):
    """Counts one more for the address since the last sweep; true once that passes the cap."""
    count = counts.get(address, 0) + 1
    counts[address] = count
    return count > cap


def expire_prefix(table, is_expired, drop=None):
    """Drops expired entries from the front of an oldest-first dict; returns how many went."""
    expired = []
    for key, value in table.items():
        if not is_expired(value):
            break
        expired.append(key)
    for key in expired:
        if drop is None:
            del table[key]
        else:
            drop(key)
    return len(expired)


class Links(dict):
    """(source XUID, target XUID) -> value, also found by either XUID without a scan."""

    def __init__(self):
        super().__init__()
        self.of = {}  # XUID -> the keys that name it

    def __setitem__(self, key, value):
        if key in self:
            super().__delitem__(key)  # a set entry moves to the end, so the dict stays oldest first for sweep()
        else:
            for xuid in key:
                self.of.setdefault(xuid, set()).add(key)
        super().__setitem__(key, value)

    def __delitem__(self, key):
        super().__delitem__(key)
        for xuid in key:
            keys = self.of.get(xuid)
            if keys is not None:
                keys.discard(key)
                if not keys:
                    del self.of[xuid]

    def pop(self, key, default=None):
        if key not in self:
            return default
        value = self[key]
        del self[key]
        return value

    def update(self, entries=(), **kwargs):
        items = entries.items() if hasattr(entries, "items") else entries
        for key, value in items:
            self[key] = value
        for key, value in kwargs.items():
            self[key] = value

    def clear(self):
        super().clear()
        self.of.clear()

    def naming(self, xuid):
        """The keys with xuid as source or target."""
        return list(self.of.get(xuid, ()))

    def sent_by(self, xuid):
        return sum(1 for source, _ in self.of.get(xuid, ()) if source == xuid)


class Pairs(dict):
    """pair_key -> LivePair, also counting the pairs each opener made without a scan."""

    def __init__(self):
        super().__init__()
        self.by_opener = {}  # address -> how many pairs it opened

    def forget(self, pair):
        if pair.opener is not None:
            count = self.by_opener[pair.opener] - 1
            if count:
                self.by_opener[pair.opener] = count
            else:
                del self.by_opener[pair.opener]

    def __setitem__(self, key, pair):
        old = self.get(key)
        if old is not None:
            self.forget(old)
        super().__setitem__(key, pair)
        if pair.opener is not None:
            self.by_opener[pair.opener] = self.by_opener.get(pair.opener, 0) + 1

    def __delitem__(self, key):
        pair = self[key]
        super().__delitem__(key)
        self.forget(pair)

    def pop(self, key, default=None):
        if key not in self:
            return default
        pair = self[key]
        del self[key]
        return pair

    def update(self, entries=(), **kwargs):
        items = entries.items() if hasattr(entries, "items") else entries
        for key, pair in items:
            self[key] = pair
        for key, pair in kwargs.items():
            self[key] = pair

    def clear(self):
        super().clear()
        self.by_opener.clear()


def padded(text, size):
    """ASCII text in a fixed field, zeros after it."""
    return text[:size].ljust(size, b"\0")


def stat_number(stat):
    """A stat's (kind, value) as a number to compare: a type-3 value is a double's bits."""
    kind, value = stat
    return DOUBLE_STRUCT.unpack(INT64_STRUCT.pack(value))[0] if kind == 3 else value


def sortable_stat(stat):
    """False for a type-3 value that is not a finite double: it cannot be ranked."""
    return stat[0] != 3 or math.isfinite(DOUBLE_STRUCT.unpack(INT64_STRUCT.pack(stat[1]))[0])


def summed_share(stat):
    """What one row's stat adds to a summed board's total."""
    kind, value = stat
    return min(value, SUMMED_ROW_CAP) if kind == 1 and value > 0 else 0


def printable(tag):
    """A requested gamertag with everything but printable ASCII dropped, at most 15 bytes."""
    return bytes(c for c in tag if 0x20 <= c <= 0x7e)[:15]


# The name check of netplay_names.c, kept in step with it by test_matchmaker.py: slurs and
# Nazi references; long ones anywhere in a name's letters, short ones as whole words.
NAMES_ANYWHERE = (
    "nigger", "nigga", "faggot", "tranny", "trannie", "shemale", "wetback", "raghead", "towelhead",
    "jigaboo", "porchmonkey", "zipperhead", "beaner", "spearchucker", "chingchong",
    "hitler", "neonazi", "natsoc", "siegheil", "fuhrer", "fuehrer", "thirdreich", "fourthreich",
    "swastika", "sonnenrad", "totenkopf", "zyklon", "holohoax", "gasthejews", "auschwitz",
    "goebbels", "himmler", "mengele", "eichmann", "mussolini", "fascis", "facist", "whitepower",
    "whitepride", "wpww", "rahowa", "bloodandhono", "fourteenwords", "kkk",
)
NAMES_WHOLE = (
    "nig", "niga", "fag", "fagot", "chink", "gook", "spic", "spick", "kike", "coon", "dyke", "paki",
    "homo", "troon", "nazi", "heil", "aryan",
)
NAMES_CODES = ("1488", "14words", "hh88", "88hh", "6mwe")
NAME_LEET = str.maketrans("0134579@$!", "oieastgasi")
MAX_NAME = 256
# A gamertag the server made from the default name, which the player's own name may replace.
FALLBACK_TAG = re.compile(rb"PLAYER[0-9A-F]{0,6}|PLA[0-9A-F]{12}")


def run_pattern(term):
    """A term's letter runs as a regex: a run of a letter needs at least as many of it."""
    return "".join(re.escape(letter) + ("{%d,}" % count if count > 1 else "+")
                   for letter, count in ((letter, len(list(run))) for letter, run in itertools.groupby(term)))


# netplay_names.c's run matching, compiled. A word is letters between non-letters. A run is
# followed by another letter, so a match always takes a whole run, as runs_at does; a term
# found inside a run is found from where that run starts too.
RE_CODES = re.compile("|".join(map(re.escape, NAMES_CODES)), re.ASCII)
RE_WHOLE = re.compile("(?<![a-z])(?:" + "|".join(map(run_pattern, NAMES_WHOLE)) + ")s*(?![a-z])", re.ASCII)
RE_ANYWHERE = re.compile("|".join(map(run_pattern, NAMES_ANYWHERE)), re.ASCII)
# Explicit ASCII classes: a latin-1 letter or digit is neither, as in the C's *c < 0x80 test.
RE_NON_ALNUM = re.compile("[^0-9A-Za-z]", re.ASCII)
RE_NON_ALPHA = re.compile("[^A-Za-z]", re.ASCII)


def name_banned(name):
    """recomp_netplay_name_banned for a name as bytes."""
    text = name.decode("latin-1")
    if len(text) > MAX_NAME or RE_CODES.search(RE_NON_ALNUM.sub("", text).lower()):
        return True
    for mapped in (text, text.translate(NAME_LEET)):
        letters = RE_NON_ALPHA.sub(" ", mapped).lower()
        joined = letters.replace(" ", "")  # letters spaced apart still spell a word
        if RE_WHOLE.search(letters) or RE_WHOLE.search(joined) or RE_ANYWHERE.search(joined):
            return True
    return False


def run_length(text, at):
    end = at
    while end < len(text) and text[end] == text[at]:
        end += 1
    return end - at


def runs_at(text, at, term):
    """Where term ends in text when its letter runs start at text[at], each at least as long, or None."""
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
    for term in NAMES_WHOLE:
        end = runs_at(word, 0, term)
        if end is not None and (end == len(word) or (word[end] == "s" and end + run_length(word, end) == len(word))):
            return True
    return False


def tag_replaceable(gamertag):
    """True for a gamertag a later logon's own name may replace: one the server made, or a banned one."""
    return bool(FALLBACK_TAG.fullmatch(gamertag)) or name_banned(gamertag)


def clean_tag(tag, length):
    """A logon's requested gamertag scrubbed to printable ASCII, or PLAYER when empty or banned."""
    wanted = printable(tag[:length])
    return b"PLAYER" if not wanted or name_banned(wanted) else wanted


def chat_banned(message):
    """recomp_netplay_chat_banned for a chat message as bytes."""
    text = message.decode("latin-1")
    if len(text) > MAX_NAME:
        return True
    alnum = "".join(c.lower() if c.isascii() and c.isalnum() else " " for c in text).split()
    for i, tok in enumerate(alnum):
        if any(term in tok for term in NAMES_CODES):
            return True
        joined = tok
        for nxt in alnum[i + 1:i + 4]:
            if len(joined) + len(nxt) > 16:
                break
            joined += nxt
            if joined in NAMES_CODES:
                return True
    for leet in (False, True):
        mapped = text.translate(NAME_LEET) if leet else text
        words = "".join(c.lower() if c.isascii() and c.isalpha() else " " for c in mapped).split()
        for i, word in enumerate(words):
            if word_banned(word):
                return True
            at = 0
            while at < len(word):
                if any(runs_at(word, at, term) is not None for term in NAMES_ANYWHERE):
                    return True
                at += run_length(word, at)
            joined, end_pos = "", []
            for j in range(i, min(len(words), i + 16)):
                if len(joined) + len(words[j]) > 32:
                    break
                joined += words[j]
                end_pos.append(len(joined))
                if j > i and j - i < 4 and word_banned(joined):
                    return True
            if len(end_pos) < 2:
                continue
            for term in NAMES_ANYWHERE:
                max_at = len(word) if len(term) >= 5 else 1
                at = 0
                while at < max_at:
                    end = runs_at(joined, at, term)
                    if end is not None:
                        for pos in end_pos:
                            if end == pos:
                                return True
                            if end < pos and joined[end] == "s" and end + run_length(joined, end) == pos:
                                return True
                            if len(term) >= 10 and end < pos and pos - end <= 2:
                                return True
                    at += run_length(joined, at)
    return False


def ina_bytes(ina):
    return struct.unpack(">I", ina)[0]


def search_wanted(filters):
    """What an OptiMatch search asks of a session: its (slot, value) equalities
    and its rank range, as (lowest, highest). None when the block is not the seven
    records the game writes, and the search then lists every open session."""
    if len(filters) != SEARCH_FILTER_BYTES:
        return None
    equalities, ranks = [], {}
    for slot in range(SEARCH_FILTER_COUNT):
        ident, _changed, value = SEARCH_FILTER.unpack_from(filters, slot * SEARCH_FILTER.size)
        if ident == SEARCH_ANY_ID:
            continue
        if ident != 0:
            return None
        if slot in (SEARCH_RANK_MAX, SEARCH_RANK_MIN):
            ranks[slot] = value
        else:
            equalities.append((slot, value))
    if len(ranks) != 2:
        return equalities, None  # the game always sends both, so one wildcard means any rank
    return equalities, (ranks[SEARCH_RANK_MIN], ranks[SEARCH_RANK_MAX])


def integer_attribute(attributes, offset):
    """One integer attribute of a session's blob, or None when the blob does not carry it."""
    if offset + 8 > len(attributes):
        return None
    return struct.unpack_from("<Q", attributes, offset)[0]


def search_slots(attributes):
    """A session's seven search slot values, each None when its blob does not carry it."""
    return tuple(integer_attribute(attributes, offset) for offset in SEARCH_SLOT)


def search_matches(slots, wanted):
    """True when a session with these search_slots answers the search's filters."""
    if wanted is None:
        return True
    equalities, ranks = wanted
    for slot, value in equalities:
        stored = slots[slot]
        # The game always sends all 27 attributes, so a short blob is another
        # client's: a value it does not carry cannot exclude it.
        if stored is None:
            continue
        # A session's own 0 for voice or language means it takes any, as the game
        # reads those two in online_search_filter_results.
        if stored != value and (stored != 0 or slot not in SEARCH_ANY_VALUE):
            return False
    if ranks is not None:
        lowest, highest = ranks
        session_low, session_high = slots[SEARCH_RANK_MIN], slots[SEARCH_RANK_MAX]
        # A host advertises the rank points it accepts, so the two ranges only
        # have to meet; the game's own "any" is the whole range 0..19.
        if session_low is not None and session_high is not None and \
                max(session_low, lowest) > min(session_high, highest):
            return False
    return True


def xuid_of(proof):
    """The XUID an HMAC LOGON's 32-byte proof must belong to."""
    return (XUID_TYPE << 48) | int.from_bytes(hashlib.sha256(proof).digest()[:6], "big")


def xuid_of_ed(public):
    """The XUID an ED_LOGON's 32-byte public key belongs to, domain-separated from HMAC proofs."""
    return (XUID_TYPE << 48) | int.from_bytes(hashlib.sha256(ED_XUID_PREFIX + public).digest()[:6], "big")


def logon_answer(key, nonce, body):
    """What an account's LOGON must carry: an HMAC, keyed by the account, of the server's nonce and every other field."""
    message = nonce + bytes((LOGON,)) + body[:LOGON_ANSWER.start] + body[LOGON_ANSWER.stop:]
    return hmac.digest(key, message, "sha256")


def ed_logon_signed(nonce, body):
    """What an ED_LOGON's signature covers: the server's nonce, the kind and every other field."""
    return nonce + bytes((ED_LOGON,)) + body[:ED_LOGON_SIGNATURE.start] + body[ED_LOGON_SIGNATURE.stop:]


def ed_upgrade_hmac(key, nonce, server_public, body):
    """What an ED_UPGRADE's HMAC must carry: proves possession of the existing HMAC account's key for
    this server, this nonce and this new Ed25519 public key, without ever sending the proof."""
    message = (nonce + server_public + bytes((ED_UPGRADE,)) +
               body[:ED_UPGRADE_SIGNATURE.start] + body[ED_UPGRADE_HMAC.stop:])
    return hmac.digest(key, message, "sha256")


def ed_upgrade_signed(nonce, server_public, body):
    """What an ED_UPGRADE's Ed25519 signature covers: nonce, server key, kind and every other field (including HMAC)."""
    return (nonce + server_public + bytes((ED_UPGRADE,)) +
            body[:ED_UPGRADE_SIGNATURE.start] + body[ED_UPGRADE_SIGNATURE.stop:])


def online(account, now):
    return account.endpoint is not None and now - account.seen <= LIVE_SECONDS


class Account:
    """One logged-on XUID. For auth "hmac", key is the SHA-256 of the proof its first logon gave, which keys its
    later answers; for "ed25519" it is the public key that signs them, and the server holds nothing secret."""

    def __init__(self, xuid, key, gamertag, title, auth="hmac"):
        self.xuid, self.key, self.gamertag, self.title, self.auth = xuid, key, gamertag, title, auth
        self.tag_replaceable = tag_replaceable(gamertag)  # Matchmaker.set_gamertag keeps it in step
        self.ina = bytes(4)
        self.endpoint, self.nonce = None, bytes(TOKEN)
        self.seen = 0.0
        self.digest = bytes(DIGEST)
        self.state, self.kid = 0, bytes(8)
        self.spectating_kid = bytes(8)  # public session currently watched in DOA TV, zero when none
        # LAN_ENDPOINT's 6 bytes (address, port) for the current socket, or None. Never stored
        # or logged, and only ever sent to a player behind the same public address.
        self.lan_endpoint = None
        # (epoch, endpoint, cookie, the previous epoch's cookie or None until asked) of its last
        # packet, so a packet need not hash again, nor every packet after a minute rolls over.
        self.cookie_cache = None
        self.rtt_samples = []  # the last RTT_SAMPLES heartbeat round trips the server timed, in ms

    @property
    def rtt_ms(self):
        """The median of rtt_samples (the upper one of an even count), or None before the first."""
        return sorted(self.rtt_samples)[len(self.rtt_samples) // 2] if self.rtt_samples else None

    @property
    def nonce(self):
        return self._nonce

    @nonce.setter
    def nonce(self, nonce):
        self._nonce = nonce
        self.relay_prefix = RELAY_HEAD + nonce  # what every RELAY to this account starts with


class LiveSession:
    def __init__(self, kid, key, host, digest, slots, attributes, now):
        self.kid, self.key, self.host, self.digest = kid, key, host, digest
        self.born = now
        self.update(slots, attributes, now)
        self.members = frozenset()  # the XUIDs the host's MEMBERS last named
        self.tv = TvSession(now)

    @property
    def public_session(self):
        """True for any public lobby (open or full); private/invite-only lobbies have 0 public capacity."""
        return self.slots[0] + self.slots[1] > 0

    def update(self, slots, attributes, now):
        self.slots, self.attributes, self.updated = list(slots), bytes(attributes), now
        self.search_slots = search_slots(self.attributes)
        self.packed_row = None  # row() packs it again; set_gamertag clears it for the host's new name

    def row(self):
        """The RESULT_ROW and attributes a RESULT carries after its body, packed once."""
        if self.packed_row is None:
            attributes = self.attributes[:MAX_ATTRIBUTES]
            self.packed_row = RESULT_ROW.pack(self.kid, self.key, self.host.xuid, padded(self.host.gamertag, 16),
                                              ina_bytes(self.host.ina), *self.slots, len(attributes)) + attributes
        return self.packed_row

    @property
    def open(self):
        # The counts are XOnlineMatchSessionCreate's: public filled, public
        # open, private filled, private open. Only an open slot is joinable.
        return self.slots[1] > 0 or self.slots[3] > 0

    @property
    def public_open(self):
        """True while a public slot is open: SEARCH lists public sessions, not invite-only ones."""
        return self.slots[1] > 0

    def effective_public_open(self, now):
        """Public open slots available to non-reserved players (excludes an active waitlist hold)."""
        if self.tv.has_reservation(now):
            return max(0, self.slots[1] - 1)
        return self.slots[1]


class Invite:
    def __init__(self, kid, answer, now):
        self.kid, self.answer, self.seen = kid, answer, now


class LivePair:
    """One CONNECT pairing, by XUID: its token, when it was last used and each side's packets this second."""

    def __init__(self, now, token, opener=None):
        self.token = token  # the same 8 random bytes to both players, which their punches carry
        self.opener = opener  # the address whose CONNECT made the pair, which PAIRS_PER_ADDRESS counts
        self.used, self.second = now, int(now)
        self.first = None  # the XUID that relayed first; the pair's other XUID counts in count_second
        self.count_first = self.count_second = 0
        self.connected = set()  # the XUIDs that have CONNECTed; both means they met
        self.met = None  # when the second of them connected, which allows writing each other's stats
        self.relay_logged = False  # once per pair when LIVE_RELAY actually forwards a packet

    def tick(self, xuid, now):
        """Counts one packet from xuid in this second and returns the count."""
        second = int(now)
        if second != self.second:
            self.second, self.count_first, self.count_second = second, 0, 0
        if self.first is None:
            self.first = xuid
        if xuid == self.first:
            self.count_first += 1
            return self.count_first
        self.count_second += 1
        return self.count_second


class Matchmaker:
    def __init__(self, relay_only=False, store=None, random_bytes=os.urandom, secret=None,
                 clock=time.monotonic, wall=time.time, inline_save=True, server_key=None,
                 log=None, log_level="info"):
        if log_level not in LOG_LEVELS:
            raise ValueError(f"unknown log_level: {log_level!r}")
        self.relay_counts = {}  # RELAYs per address since the last sweep
        self.account_days, self.day = {}, None  # accounts each address registered today
        self.answer_bytes = {}  # Live answer bytes per address since the last sweep
        self.relay_only = relay_only  # players never learn each other's address
        self.secret = secret if secret is not None else os.urandom(32)  # cookie key; a test fixes it
        # The Ed25519 seed ED_NONCE answers are signed with, which clients pin: --store keeps it,
        # and a test fixes it. A store's key replaces a random one, never one given here.
        self.server_key_given = server_key is not None
        self.set_server_key(server_key if server_key is not None else os.urandom(32))
        self.clock, self.wall = clock, wall  # the loop clock the packets count in, and the one the store keeps
        self.log = log
        self.log_level = LOG_LEVELS.index(log_level)
        self.cap_logged = set()  # cap kinds already logged this minute/status window
        self.online_accounts = set()  # XUIDs currently logged as online, for timeout detection in sweep()
        self.swept = 0.0
        self.relayed = self.relayed_bytes = self.over_cap = self.bad_cookies = 0  # since the last status line
        self.random_bytes = random_bytes
        # Live, by XUID, virtual address, session id, (from, to), (board, XUID) and unordered XUID pairs.
        self.accounts, self.by_ina, self.by_endpoint = {}, {}, {}
        self.tags_lower = {}  # lowercase gamertag -> the XUIDs that hold it, so a logon need not scan every account
        self.sessions = {}  # oldest first: sessions are added in born order
        self.sessions_by_host = {}  # host XUID -> its sessions' ids
        self.tv = MatchmakerTv(
            self, header=header, online=online, padded=padded, ina_bytes=ina_bytes,
            hresult_ok=HRESULT_OK, e_fail=E_FAIL, e_invalidarg=E_INVALIDARG,
            e_accessdenied=E_ACCESSDENIED, max_results=MAX_RESULTS,
            max_attributes=MAX_ATTRIBUTES, asked=ASKED)
        self.friends, self.mutes = {}, {}
        self.requests, self.invites = Links(), Links()  # by (source, target) XUIDs, oldest first
        self.stats, self.feedback = {}, {}
        self.stats_by_board = {}  # board -> the XUIDs with a row on it, so a ranking reads only its board
        self.boards_of = {}  # XUID -> the boards it has a row on, for MAX_BOARDS without a scan
        self.feedback_kinds = {}  # target XUID -> its feedback types, for MAX_FEEDBACK_KINDS
        # (target XUID, type) -> the sender XUIDs that sent it, each counted once
        self.live_pairs = Pairs()  # CONNECT pairs, by pair_key of two XUIDs, and when last used
        self.met = {}  # CONNECT pairs and when both first connected, oldest first, which allows writing each other's stats
        self.rankings = {}  # each board's sorted ranking and XUID -> rank, until the board is written
        self.summed = {}  # a summed board's source board -> its totals, until that board is written
        self.live_counts = {}  # Live packets per address since the last sweep
        self.connect_counts = {}  # CONNECTs per address since the last sweep
        self.qos_counts = {}  # SEARCH_QOS per address since the last sweep
        # (host XUID, searcher XUID, tag, entry and sequence bytes) -> when the host's answer stops being
        # forwarded, oldest first: a host answers only a probe the server forwarded to it.
        self.qos_pending = {}
        self.qos_pending_by_searcher = {}  # searcher XUID -> count in qos_pending
        self.ed_counts = {}  # Ed25519 signs and checks per IPv4 or IPv6 /48 since the last sweep
        self.ed_global_count = 0  # Ed25519 signs and checks across all sources since the last sweep
        self.ed_nonce_cache = {}  # challenge key -> (xuid, issued, known, signature), so resends never re-sign
        self.chat_times = {}  # XUID -> recent chat timestamps for per-account flood cap
        self.account_counts, self.minute = {}, None  # new accounts each IPv4 or IPv6 /48 registered this minute
        # (endpoint, socket nonce, request) -> (XUID, nonce, expires, its LOGON's hash and answer once it has one)
        self.challenges = {}  # oldest first
        self.challenge_keys = {}  # address -> its challenges' keys, oldest first, so a flood drops only its own
        self.challenge_resent = set()  # challenge keys repeated before their LOGON, excluded from RTT samples
        self.live_cache = {}  # (endpoint, nonce, request, kind) -> (answers, expires)
        self.cache_keys = {}  # address -> its cached keys, oldest first, so one address cannot fill the cache
        self.cache_sizes, self.cache_bytes = {}, 0  # each cached answer's bytes, and their total
        self.ina_next = 0x010000  # the first is 10.1.0.1
        self.connects = self.pushes = self.registered = 0
        self.store = store
        self.inline_save = inline_save  # handle() writes the store itself; serve() writes it off the loop instead
        self.dirty = False
        self.store_unreadable = False
        self.stored = 0.0
        if store:
            self.store_unreadable = self.load() == "unreadable"
            # A key the store does not hold yet is written with the next save, before a client can pin
            # one that a restart would replace. An unreadable store is never overwritten.
            if not self.store_unreadable:
                self.dirty = self.dirty or self.server_key_stored != self.server_seed

    def set_server_key(self, seed):
        self.server_seed, self.server_public = seed, ed25519.public_key(seed)
        self.server_key_stored = None  # the seed the store holds, once load() reads one

    def emit(self, level, message):
        """Writes one Live event line when logging is enabled at or above level. Never logs public IPs."""
        if self.log is not None and self.log_level >= level:
            self.log(f"live event: {message}")

    def label(self, account):
        """Gamertag and virtual 10.x.x.x address, matching client logs without exposing public endpoints."""
        tag = printable(account.gamertag).decode("ascii") or f"xuid:{account.xuid:016x}"
        ina = socket.inet_ntoa(account.ina) if len(account.ina) == 4 else "0.0.0.0"
        return f"{tag}({ina})"

    def xuid_label(self, xuid):
        account = self.accounts.get(xuid)
        return self.label(account) if account is not None else f"xuid:{xuid:016x}"

    def ina_label(self, ina):
        account = self.by_ina.get(ina)
        return self.label(account) if account is not None else socket.inet_ntoa(ina)

    def build_short(self, digest):
        return printable(digest[:8]).decode("ascii") or digest[:8].hex()

    def log_cap(self, kind, account=None):
        """Logs a rate-limit cap once per kind per minute/status window so floods cannot spam the log."""
        if kind in self.cap_logged:
            return
        self.cap_logged.add(kind)
        who = f" {self.label(account)}" if account is not None else ""
        self.emit(LOG_INFO, f"rate limit kind={kind}{who}")

    def handle(self, data, sender, now):
        """Returns the (packet, endpoint) answers to one packet from sender."""
        if len(data) < 6 + TOKEN or data[:4] != MAGIC or data[4] != VERSION:
            return []
        pushes = self.sweep(now) if now - self.swept >= 1.0 else []
        if self.inline_save:
            self.maybe_save(now)
        kind = data[5]
        if kind == LIVE_RELAY:
            return pushes + self.live_relay(data, sender, now)  # the hot path: it slices only what it forwards
        if kind == SEARCH_QOS:
            return pushes + self.search_qos(data, sender, now)
        if kind == TV_PUBLISH:
            return pushes + self.tv.handle_publish(data[6:6 + TOKEN], data[6 + TOKEN:ASKED], data[ASKED:], data, sender, now)
        if kind < LOGON:
            return pushes  # a kind the removed room protocol used
        return pushes + self.live(kind, data[6:6 + TOKEN], data[6 + TOKEN:ASKED], data[ASKED:], data, sender, now)

    def check_cookie(self, sender, cookie, nonce, now, account):
        """(answers saying this minute's cookie, None) when the cookie is good, else (None, the answer to send).

        account is by_endpoint's at sender, or None, whose cookie_cache keeps the hashes."""
        epoch = int(now // COOKIE_SECONDS)
        cached = account.cookie_cache if account is not None else None
        if cached is None or cached[0] != epoch or cached[1] != sender:
            # The minute rolled over at the same endpoint: its cookie is the previous one now.
            previous = cached[2] if cached is not None and cached[0] == epoch - 1 and cached[1] == sender else None
            cached = (epoch, sender, self.cookie(sender, epoch), previous)
            if account is not None:
                account.cookie_cache = cached
        fresh = cached[2]
        if hmac.compare_digest(cookie, fresh):
            return [], None
        refresh = [(COOKIE_HEAD + nonce + fresh, sender)]
        previous = cached[3]
        if previous is None:
            previous = self.cookie(sender, epoch - 1)
            if account is not None:
                account.cookie_cache = cached[:3] + (previous,)
        if not hmac.compare_digest(cookie, previous):
            self.bad_cookies += 1
            return None, refresh
        return refresh, None

    def cookie(self, sender, epoch):
        """The first bytes of an HMAC of the sender's endpoint and a minute's epoch, which only the server can make."""
        return hmac.digest(self.secret, endpoint(sender) + struct.pack(">q", epoch), "sha256")[:TOKEN]

    def sweep(self, now):
        self.swept = now
        for counts in (self.relay_counts, self.live_counts, self.answer_bytes,
                       self.connect_counts, self.qos_counts, self.ed_counts):
            counts.clear()
        self.ed_global_count = 0
        for xuid in [x for x, times in self.chat_times.items() if all(now - t >= CHAT_WINDOW_SECONDS for t in times)]:
            del self.chat_times[xuid]
        # Entries expire in insertion order, so each walk stops at the first live one.
        expire_prefix(self.qos_pending, lambda expires: expires <= now, self._drop_qos_pending)
        expire_prefix(self.challenges, lambda pending: pending[2] <= now, self.take_challenge)
        if int(now // 60) != self.minute:
            self.minute = int(now // 60)
            self.account_counts.clear()
            self.cap_logged.clear()
        if int(now // 86400) != self.day:
            if self.day is not None:  # the first sweep keeps what came before it
                self.account_days.clear()
            self.day = int(now // 86400)
        for key in [key for key, pair in self.live_pairs.items() if now - pair.used > PAIR_SECONDS]:
            del self.live_pairs[key]
            self.emit(LOG_DEBUG, f"pair expired {self.xuid_label(key[0])} <-> {self.xuid_label(key[1])}")
        expire_prefix(self.met, lambda when: now - when > MET_SECONDS)
        # A session is only joinable while its host is online.
        pushes = []
        gone = [kid for kid, session in self.sessions.items() if not online(session.host, now)]
        ended = []
        for kid in gone:
            session, closed_pushes = self.del_session(kid, now)
            ended.append(session)
            pushes.extend(closed_pushes)
            self.emit(LOG_INFO, f"session expired kid={session.kid.hex()} host={self.label(session.host)} "
                                f"members={len(session.members)}")
        self.drop_session_invites(ended)  # an invite to a session that has ended joins nothing
        pushes.extend(self.tv.sweep(now))
        for xuid in list(self.online_accounts):
            account = self.accounts.get(xuid)
            if account is None or not online(account, now):
                self.online_accounts.discard(xuid)
                if account is not None:
                    self.emit(LOG_INFO, f"logoff {self.label(account)} reason=timeout")
        dropped = expire_prefix(self.requests, lambda when: now - when > REQUEST_SECONDS)
        dropped += expire_prefix(self.invites, lambda invite: now - invite.seen > INVITE_SECONDS)
        self.dirty = self.dirty or bool(dropped)  # the store drops them too
        expire_prefix(self.live_cache, lambda entry: entry[1] <= now, self.uncache)
        return pushes

    def uncache(self, key):
        """Drops one cached answer, its bytes and its address's key."""
        self.live_cache.pop(key, None)
        self.cache_bytes -= self.cache_sizes.pop(key, 0)
        src = source(key[0])
        keys = self.cache_keys.get(src)
        if keys is not None:
            keys.pop(key, None)
            if not keys:
                del self.cache_keys[src]

    # Live. Answers start with the header and the receiver's
    # nonce; a request that repeats, as a client resends until it hears, gets its
    # first answer again instead of a second account, invite or feedback.

    def live(self, kind, nonce, cookie, body, data, sender, now):
        check = LIVE_CHECKS.get(kind)
        if len(data) > MAX_PACKET or check is None or not check(body):
            return []
        refresh, refused = self.check_cookie(sender, cookie, nonce, now, self.by_endpoint.get(sender))
        if refused is not None:
            return refused
        src = source(sender)
        if over(self.live_counts, src, LIVE_PER_SECOND):
            self.over_cap += 1
            self.log_cap("live", self.online_at(sender, now))
            return refresh
        if kind in READ_ONLY_KINDS and self.answer_bytes.get(src, 0) >= LIVE_BYTES_PER_SECOND:
            self.over_cap += 1  # spent already: budgeted() would drop whatever it built
            return refresh
        key = (sender, nonce, body[:4], kind)
        cached = self.live_cache.get(key)
        if cached is not None and cached[1] > now:
            return self.budgeted(cached[0], sender, src) + refresh
        answers = self.live_request(kind, body, nonce, sender, now)
        # Nothing to repeat for an empty answer: a retry may yet succeed, so it is asked again.
        # CONNECT is not cached either: it changes nothing twice, its answer must name the
        # endpoints as they are now, and its repeats then meet the CONNECT cap. Nor are
        # CHALLENGE and LOGON: the challenges repeat a nonce and its LOGON's answer themselves,
        # so a logon never depends on room in this cache. Nor are their Ed25519 forms, nor
        # HEARTBEAT, whose answer says whether the account is online now.
        if not answers or kind in (CONNECT, CHALLENGE, LOGON, ED_CHALLENGE, ED_LOGON, ED_UPGRADE, HEARTBEAT,
                                   TV_LIST, TV_WATCH, TV_LOBBY_STATE):
            return self.budgeted(answers, sender, src) + refresh
        sent = self.budgeted(answers, sender, src)
        # CHAT answers carry DONE to the sender first and CHAT_MSG broadcasts after: cache only
        # the sender's DONE so a UDP retry does not rebroadcast the message to the lobby.
        cached_answers = answers[:1] if kind == CHAT else answers
        size = sum(len(packet) for packet, _ in cached_answers)
        # A dropped read changed nothing, so its retry may as well be answered afresh.
        if (not sent and kind in READ_ONLY_KINDS) or size > MAX_CACHE_BYTES:
            return sent + refresh
        keys = self.cache_keys.get(src)
        if key not in self.live_cache:
            if keys is not None and len(keys) >= CACHE_PER_ADDRESS:
                self.uncache(next(iter(keys)))  # the address's oldest makes room, so its newest retries stay safe
            elif len(self.live_cache) >= MAX_CACHE:
                return sent + refresh
        self.uncache(key)  # an expired entry refreshed in place would sit out of expiry order
        while self.live_cache and self.cache_bytes + size > MAX_CACHE_BYTES:
            self.uncache(next(iter(self.live_cache)))  # the oldest, as expiry would drop it
        if not self.live_cache:
            self.cache_bytes = 0  # nothing left to count, even if a test replaced the cache
        self.cache_keys.setdefault(src, {})[key] = None
        self.live_cache[key] = (cached_answers, now + CACHE_SECONDS)
        self.cache_sizes[key] = size
        self.cache_bytes += size
        return sent + refresh

    def budgeted(self, answers, sender, src=None):
        """The answers, or none once they would take the address past its answer bytes this second.

        A request is small and its answer may not be (100 rows of stats), so counting requests
        alone lets one address pull megabytes a second out of the server."""
        if src is None:
            src = source(sender)
        size = sum(len(packet) for packet, _ in answers)
        spent = self.answer_bytes.get(src, 0)
        if spent + size > LIVE_BYTES_PER_SECOND:
            self.over_cap += 1
            self.log_cap("bytes", self.by_endpoint.get(sender))
            return []
        self.answer_bytes[src] = spent + size
        return answers

    def live_relay(self, data, sender, now):
        """One Live pair's guest datagram, forwarded to the other player as RELAY."""
        if len(data) < ASKED + LIVE_RELAY_DESTINATION + DATAGRAM_HEAD or len(data) > ASKED + MAX_RELAY:
            return []
        account = self.by_endpoint.get(sender)
        refresh, refused = self.check_cookie(sender, data[6 + TOKEN:ASKED], data[6:6 + TOKEN], now, account)
        if refused is not None:
            return refused
        other = self.by_ina.get(data[ASKED:ASKED + LIVE_RELAY_DESTINATION])
        if (account is None or not online(account, now) or other is None or other is account or
                not online(other, now)):
            return refresh
        me, datagram = account, ASKED + LIVE_RELAY_DESTINATION  # where the guest datagram starts in data
        pair = self.live_pairs.get(pair_key(me.xuid, other.xuid))
        if (pair is None or now - pair.used > PAIR_SECONDS or not data.startswith(DATAGRAM_MAGIC, datagram) or
                not DATAGRAM_FIRST <= data[datagram + 4] <= DATAGRAM_LAST):
            return refresh
        # As another pair's relay: the pair's own cap is checked first, so its
        # drops do not use up the address's share.
        if pair.tick(me.xuid, now) > RELAY_PER_SECOND or over(self.relay_counts, source(sender), RELAY_PER_ADDRESS):
            self.over_cap += 1
            self.log_cap("relay", me)
            return refresh
        pair.used = now
        if not pair.relay_logged:
            pair.relay_logged = True
            self.emit(LOG_INFO, f"relay active {self.label(me)} -> {self.label(other)}")
        # The sender's virtual address, not whatever the client claimed, after the datagram's magic and version.
        packet = b"".join((other.relay_prefix, data[datagram:datagram + 5], me.ina, data[datagram + 9:]))
        self.relayed += 1
        self.relayed_bytes += len(packet)
        if refresh:
            return [(packet, other.endpoint)] + refresh
        return [(packet, other.endpoint)]

    def _drop_qos_pending(self, key):
        expires = self.qos_pending.pop(key, None)
        if expires is not None:
            searcher = key[1]
            left = self.qos_pending_by_searcher.get(searcher, 0) - 1
            if left > 0:
                self.qos_pending_by_searcher[searcher] = left
            else:
                self.qos_pending_by_searcher.pop(searcher, None)
        return expires

    def search_qos(self, data, sender, now):
        """A search-time QoS probe to a listed host, or the host's answer, forwarded with the
        sender's virtual address. Neither side learns the other's endpoint. A probe needs a
        session of the host's that the searcher may join; an answer needs the probe it answers."""
        if len(data) != ASKED + LIVE_RELAY_DESTINATION + QOS_BODY:
            return []
        account = self.by_endpoint.get(sender)
        refresh, refused = self.check_cookie(sender, data[6 + TOKEN:ASKED], data[6:6 + TOKEN], now, account)
        if refused is not None:
            return refused
        other = self.by_ina.get(data[ASKED:ASKED + LIVE_RELAY_DESTINATION])
        if (account is None or not online(account, now) or other is None or other is account or
                not online(other, now) or other.digest != account.digest):
            return refresh
        me, body = account, data[ASKED + LIVE_RELAY_DESTINATION:]
        if body[4] & 1:
            # Valid host replies to pending probes do not consume the host's probe cap.
            expires = self._drop_qos_pending((me.xuid, other.xuid, body[:4]))
            if expires is None or expires <= now:
                if over(self.qos_counts, source(sender), QOS_PER_SECOND):
                    self.over_cap += 1
                return refresh
        else:
            if over(self.qos_counts, source(sender), QOS_PER_SECOND):
                self.over_cap += 1
                return refresh
            if not any(self.may_join(me, self.sessions[kid]) for kid in self.sessions_by_host.get(other.xuid, ())):
                return refresh
            key = (other.xuid, me.xuid, body[:4])
            self._drop_qos_pending(key)  # a repeat moves to the end, which keeps expiry order
            if self.qos_pending_by_searcher.get(me.xuid, 0) >= QOS_PENDING_PER_SEARCHER:
                self.over_cap += 1
                return refresh
            if len(self.qos_pending) >= MAX_QOS_PENDING:
                self._drop_qos_pending(next(iter(self.qos_pending)))
            self.qos_pending[key] = now + QOS_SECONDS
            self.qos_pending_by_searcher[me.xuid] = self.qos_pending_by_searcher.get(me.xuid, 0) + 1
        return [(SEARCH_QOS_HEAD + other.nonce + me.ina + body, other.endpoint)] + refresh

    def live_request(self, kind, body, nonce, sender, now):
        return LIVE_HANDLERS[kind](self, body, nonce, sender, now)

    def live_tv_list(self, body, nonce, sender, now):
        return self.tv.handle_list(body, nonce, sender, now)

    def live_tv_watch(self, body, nonce, sender, now):
        return self.tv.handle_watch(body, nonce, sender, now)

    def live_tv_lobby_state(self, body, nonce, sender, now):
        return self.tv.handle_lobby_state(body, sender, now)

    def session_member(self, session, account):
        """True when account hosts session or is present in it as a listed member or paired joiner."""
        if session.host is account:
            return True
        return (account.kid == session.kid and (account.state & PRESENCE_SESSION) != 0 and
                (account.xuid in session.members or pair_key(account.xuid, session.host.xuid) in self.live_pairs))

    def live_chat(self, body, nonce, sender, now):
        """Sanitizes, slur-checks and broadcasts one text chat message to a session's members and spectators."""
        req, kid, length = CHAT_BODY.unpack_from(body)
        raw = body[CHAT_BODY.size:CHAT_BODY.size + length]
        me = self.online_at(sender, now)
        if me is None:
            return self.done(req, E_ACCESSDENIED, sender, nonce)
        session = self.sessions.get(kid)
        if session is None or not self.session_member(session, me):
            return self.done(req, E_INVALIDARG, sender, nonce)
        times = [t for t in self.chat_times.get(me.xuid, ()) if now - t < CHAT_WINDOW_SECONDS]
        if len(times) >= CHAT_PER_WINDOW:
            self.chat_times[me.xuid] = times
            return self.done(req, E_FAIL, sender, nonce)
        # Count every attempt before filtering so rejected spam still hits the flood cap.
        times.append(now)
        self.chat_times[me.xuid] = times
        clean = bytes(c for c in raw if 0x20 <= c <= 0x7e).strip()
        if not clean or chat_banned(clean):
            return self.done(req, E_INVALIDARG, sender, nonce)
        payload = CHAT_MSG_BODY.pack(kid, me.xuid, padded(me.gamertag, 16), len(clean)) + clean
        answers = self.done(req, HRESULT_OK, sender, nonce)
        for account in self.by_endpoint.values():
            if not online(account, now) or not self.session_member(session, account):
                continue
            if account is not me and me.xuid in self.mutes.get(account.xuid, ()):
                continue
            answers.append((header(CHAT_MSG) + account.nonce + payload, account.endpoint))
        return answers

    def live_members(self, body, nonce, sender, now):
        """A host's session players, from the game's own table (g_session_players): the
        only word on membership that is not the member's own. Anyone else's list is ignored."""
        req, kid, count = MEMBERS_BODY.unpack_from(body)
        me = self.online_at(sender, now)
        session = self.sessions.get(kid)
        if me is not None and session is not None and session.host is me:
            updated = frozenset(MEMBERS_XUIDS[count].unpack_from(body, MEMBERS_BODY.size))
            if updated != session.members:
                added = sorted(self.xuid_label(xuid) for xuid in updated - session.members)
                removed = sorted(self.xuid_label(xuid) for xuid in session.members - updated)
                parts = [f"session members kid={kid.hex()} host={self.label(me)} count={len(updated)}"]
                if added:
                    parts.append("+" + ",".join(added))
                if removed:
                    parts.append("-" + ",".join(removed))
                self.emit(LOG_INFO, " ".join(parts))
                session.members = updated
            return self.tv.on_members_changed(session, now)
        return []

    def live_lan_endpoint(self, body, nonce, sender, now):
        """A player's own LAN address and port, which only a player behind the same
        public address is ever told (live_connect). Only private/CGNAT/link-local IPv4
        addresses are stored; anything else clears it."""
        _, address, port = LAN_ENDPOINT_BODY.unpack(body)
        me = self.online_at(sender, now)
        if me is not None:
            me.lan_endpoint = address + struct.pack(">H", port) if port and lan_ipv4_ok(address) else None
        return []

    def online_at(self, sender, now):
        account = self.by_endpoint.get(sender)
        return account if account is not None and online(account, now) else None

    def next_ina(self):
        """10.x.y.z, unique among the accounts, never 10.0.* or 10.255.*, and never a .0 host part."""
        for _ in range(0xfe * 0xff00):  # every address that rule allows
            ina_next = self.ina_next + 1
            if ina_next & 0xff == 0:
                ina_next += 1
            if not 0x010001 <= ina_next <= 0xfeffff:
                ina_next = 0x010001
            self.ina_next = ina_next
            ina = bytes((10, ina_next >> 16, (ina_next >> 8) & 0xff, ina_next & 0xff))
            if ina not in self.by_ina:
                return ina
        return bytes(4)

    def taken_tag(self, wanted, xuid):
        """wanted, or wanted with a digit; past nine of those, with the XUID's own hex digits,
        which no other account has, so every player who sends the default name gets one."""
        def free(candidate):
            owners = self.tags_lower.get(candidate.lower())
            return not owners or owners <= {xuid}  # nobody else holds it

        candidates = [wanted] + [wanted[:14] + bytes((digit,)) for digit in b"123456789"]
        candidates += [wanted[:9] + b"%06X" % (xuid & 0xffffff), wanted[:3] + b"%012X" % (xuid & 0xffffffffffff)]
        # A suffix can spell a banned name ("148" + "8"), so each candidate is checked again.
        return next((candidate for candidate in candidates if free(candidate) and not name_banned(candidate)), None)

    def add_account(self, account):
        """Adds an account whose virtual address is set, with every index that finds it."""
        self.accounts[account.xuid] = account
        self.by_ina[account.ina] = account
        for board in self.boards_of.get(account.xuid, ()):
            self.summed.pop(board, None)  # a row kept without its account was not counted; now it is
        self.tags_lower.setdefault(account.gamertag.lower(), set()).add(account.xuid)

    def untag(self, account):
        owners = self.tags_lower.get(account.gamertag.lower())
        if owners is not None:
            owners.discard(account.xuid)
            if not owners:
                del self.tags_lower[account.gamertag.lower()]

    def set_gamertag(self, account, gamertag):
        self.untag(account)
        account.gamertag = gamertag
        account.tag_replaceable = tag_replaceable(gamertag)
        self.tags_lower.setdefault(gamertag.lower(), set()).add(account.xuid)
        for kid in self.sessions_by_host.get(account.xuid, ()):
            self.sessions[kid].packed_row = None  # its RESULT rows name the host

    def add_session(self, session):
        self.sessions[session.kid] = session
        self.sessions_by_host.setdefault(session.host.xuid, set()).add(session.kid)

    def del_session(self, kid, now=None):
        """Removes a session from every index, clears its spectators, and returns (session, close pushes)."""
        session = self.sessions.pop(kid)
        kids = self.sessions_by_host[session.host.xuid]
        kids.discard(kid)
        if not kids:
            del self.sessions_by_host[session.host.xuid]
        return session, self.tv.on_session_deleted(session, now)

    def evict_account(self, now, pushes=None):
        """Makes room in a full table: the account offline longest, and everything that names it.

        One with no stats or friends goes first, so throwaway accounts make room for each other."""
        offline = [account for account in self.accounts.values() if not online(account, now)]
        if not offline:
            return False
        account = min(offline, key=lambda account: (account.xuid in self.boards_of or
                                                    bool(self.friends.get(account.xuid)), account.seen))
        xuid = account.xuid
        self.online_accounts.discard(xuid)
        evict_pushes = self.tv.unwatch(xuid, now)
        _, ended_pushes = self.end_sessions(account, now, reason="evict")
        self.emit(LOG_INFO, f"account evicted {self.label(account)}")
        if pushes is not None:
            pushes.extend(evict_pushes)
            pushes.extend(ended_pushes)
        self.untag(account)
        del self.accounts[xuid]
        self.by_ina.pop(account.ina, None)
        if self.by_endpoint.get(account.endpoint) is account:
            del self.by_endpoint[account.endpoint]
        for other in self.friends.pop(xuid, ()):
            self.drop_friend(other, xuid)  # both directions, as a removal does
        for key in self.requests.naming(xuid):
            del self.requests[key]
        for key in self.invites.naming(xuid):
            del self.invites[key]
        self.mutes.pop(xuid, None)
        for owner in [owner for owner, mutes in self.mutes.items() if xuid in mutes]:
            self.mutes[owner].discard(xuid)
            if not self.mutes[owner]:
                del self.mutes[owner]
        self.feedback_kinds.pop(xuid, None)
        self.chat_times.pop(xuid, None)
        for (target, kind), senders in list(self.feedback.items()):
            if target == xuid:
                del self.feedback[(target, kind)]  # its rows go with it as the target
                continue
            senders.discard(xuid)  # and it no longer counts as a sender
            if not senders:
                del self.feedback[(target, kind)]
                kinds = self.feedback_kinds.get(target, set())
                kinds.discard(kind)
                if not kinds:
                    self.feedback_kinds.pop(target, None)
        for board in self.boards_of.pop(xuid, ()):
            stats = self.stats.pop((board, xuid), {})
            rows = self.stats_by_board.get(board)
            if rows is not None:
                rows.discard(xuid)
                if not rows:
                    del self.stats_by_board[board]
            self.rankings.pop(board, None)
            totals = self.summed.get(board)
            if totals is not None:
                for stat_id, stat in stats.items():
                    if stat_id < SUMMED_STATS:
                        totals[stat_id] -= summed_share(stat)
        for key in [key for key in self.live_pairs if xuid in key]:
            del self.live_pairs[key]
        self.met = {key: when for key, when in self.met.items() if xuid not in key}
        self.dirty = True
        return True

    def live_challenge(self, body, nonce, sender, now):
        req, xuid = CHALLENGE_BODY.unpack(body)
        key = (sender, nonce, body[:4])
        if key in self.ed_nonce_cache:
            self.take_challenge(key)  # a fallback CHALLENGE replaces an unanswered ED_CHALLENGE under the same id
        issued = self.issue_challenge(key, xuid, sender, now)
        return [(NONCE_HEAD + nonce + NONCE_BODY.pack(req, xuid in self.accounts, issued), sender)]

    def ed_over_cap(self, sender):
        """True when the whole server or the sender's IPv4 / IPv6 /48 is past its Ed25519 cap this second."""
        if self.ed_global_count >= ED_GLOBAL_PER_SECOND:
            self.over_cap += 1
            return True
        if over(self.ed_counts, account_source(sender), ED_PER_SECOND):
            self.over_cap += 1
            return True
        self.ed_global_count += 1
        return False

    def ed_target(self, ed_xuid, legacy_xuid):
        """The XUID and status (0 new, 1 known Ed25519, 2 upgrade HMAC -> Ed25519) for an ED_CHALLENGE."""
        if ed_xuid in self.accounts:
            return ed_xuid, ED_STATUS_KNOWN
        if legacy_xuid and legacy_xuid != ed_xuid:
            legacy = self.accounts.get(legacy_xuid)
            if legacy is not None:
                return legacy_xuid, ED_STATUS_UPGRADE if legacy.auth == "hmac" else ED_STATUS_KNOWN
        return ed_xuid, ED_STATUS_NEW

    def live_ed_challenge(self, body, nonce, sender, now):
        """CHALLENGE's nonce, signed with the server's key, so a client that pinned the key can tell
        the server's answer from one forged from its address. Names legacy_xuid with status 2 when an
        existing HMAC account can upgrade in place, or status 1 once upgraded."""
        req, ed_xuid, legacy_xuid = ED_CHALLENGE_BODY.unpack(body)
        xuid, status = self.ed_target(ed_xuid, legacy_xuid)
        key = (sender, nonce, body[:4])
        issued = self.issue_challenge(key, xuid, sender, now)
        cached = self.ed_nonce_cache.get(key)
        if cached is not None and cached[:3] == (xuid, issued, status):
            signature = cached[3]
        else:
            if self.ed_over_cap(sender):
                return []  # the client asks again in 500 ms
            signature = ed25519.sign(self.server_seed, ED_NONCE_LABEL + issued + ED_NONCE_SIGNED.pack(req, xuid, status),
                                     self.server_public)
            self.ed_nonce_cache[key] = (xuid, issued, status, signature)
        return [(ED_NONCE_HEAD + nonce + ED_NONCE_BODY.pack(req, status, xuid, issued, self.server_public, signature),
                 sender)]

    def issue_challenge(self, key, xuid, sender, now):
        """A nonce for one logon: of this socket, this request id and this XUID, for CHALLENGE_SECONDS."""
        pending = self.challenges.get(key)
        if pending is None or pending[0] != xuid or pending[2] <= now:
            self.take_challenge(key)  # a new one is the newest, wherever the old one was
            src = source(sender)
            mine = self.challenge_keys.get(src, ())
            # An address past its share drops its own oldest, so only a table full of
            # other addresses' costs anyone else a challenge: the oldest of all, whose LOGON is refused.
            if len(mine) >= CHALLENGES_PER_ADDRESS:
                self.take_challenge(next(iter(mine)))
            elif len(self.challenges) >= MAX_CHALLENGES:
                self.take_challenge(next(iter(self.challenges)))
            pending = self.challenges[key] = (xuid, self.random_bytes(CHALLENGE_BYTES), now + CHALLENGE_SECONDS, None)
            self.challenge_keys.setdefault(src, {})[key] = None
        else:
            self.challenge_resent.add(key)  # a resent CHALLENGE makes the NONCE->LOGON RTT ambiguous
        # A repeat says the same nonce while it lasts, so a resend never outdates an answer on its way.
        return pending[1]

    def take_challenge(self, key):
        """Removes one challenge, with its address's note and cached ED_NONCE signature, and returns it or None."""
        self.ed_nonce_cache.pop(key, None)
        self.challenge_resent.discard(key)
        src = source(key[0])
        keys = self.challenge_keys.get(src)
        if keys is not None:
            keys.pop(key, None)
            if not keys:
                del self.challenge_keys[src]
        return self.challenges.pop(key, None)

    def live_logon(self, body, nonce, sender, now):
        req, xuid, answer, digest, title, state, kid, length, tag = LOGON_BODY.unpack(body)
        return self._logon(body, nonce, sender, now, req, xuid, digest, title, state, kid, length, tag,
                           lambda account, issued, ed_nonce: self._auth_hmac(xuid, answer, body, account, issued, ed_nonce))

    def live_ed_logon(self, body, nonce, sender, now):
        req, xuid, public, signature, digest, title, state, kid, length, tag = ED_LOGON_BODY.unpack(body)
        return self._logon(body, nonce, sender, now, req, xuid, digest, title, state, kid, length, tag,
                           lambda account, issued, ed_nonce: self._auth_ed(xuid, public, signature, body, sender,
                                                                           account, issued, ed_nonce))

    def live_ed_upgrade(self, body, nonce, sender, now):
        req, xuid, public, signature, answer, digest, title, state, kid, length, tag = ED_UPGRADE_BODY.unpack(body)
        return self._logon(body, nonce, sender, now, req, xuid, digest, title, state, kid, length, tag,
                           lambda account, issued, ed_nonce: self._auth_ed_upgrade(xuid, public, signature, answer,
                                                                                   body, sender, account, issued,
                                                                                   ed_nonce))

    def _auth_hmac(self, xuid, answer, body, account, issued, ed_nonce):
        """Authenticates a plain LOGON: proof on registration, HMAC on subsequent logons."""
        if ed_nonce is not None or (account is not None and account.auth != "hmac"):
            return ("deny",)  # an Ed25519 account or ED_CHALLENGE never answers a plain LOGON
        if account is None:
            return ("new", "hmac", hashlib.sha256(answer).digest()) if xuid == xuid_of(answer) else ("deny",)
        return ("ok", account) if hmac.compare_digest(answer, logon_answer(account.key, issued, body)) else ("deny",)

    def _auth_ed(self, xuid, public, signature, body, sender, account, issued, ed_nonce):
        """Authenticates an ED_LOGON: public key matches xuid_of_ed on registration, or stored key on logon."""
        if (ed_nonce is None or ed_nonce[0] != xuid or ed_nonce[1] != issued or
                ed_nonce[2] not in (ED_STATUS_NEW, ED_STATUS_KNOWN) or ed25519.is_small_order(public)):
            return ("deny",)
        if account is None:
            if xuid != xuid_of_ed(public):
                return ("deny",)
        elif account.auth != "ed25519" or account.key != public:
            return ("deny",)
        if self.ed_over_cap(sender):
            return ("drop",)  # the challenge stays unused, and the client asks again in 500 ms
        if not ed25519.verify(public, ed_logon_signed(issued, body), signature):
            return ("deny",)
        return ("new", "ed25519", public) if account is None else ("ok", account)

    def _auth_ed_upgrade(self, xuid, public, signature, answer, body, sender, account, issued, ed_nonce):
        """Authenticates a one-time ED_UPGRADE: checks HMAC first (zero Ed CPU), then Ed25519, and upgrades in place."""
        if (ed_nonce is None or ed_nonce[:3] != (xuid, issued, ED_STATUS_UPGRADE) or
                account is None or account.auth != "hmac" or ed25519.is_small_order(public)):
            return ("deny",)
        if not hmac.compare_digest(answer, ed_upgrade_hmac(account.key, issued, self.server_public, body)):
            return ("deny",)
        if self.ed_over_cap(sender):
            return ("drop",)  # the challenge stays unused, and the client asks again in 500 ms
        if not ed25519.verify(public, ed_upgrade_signed(issued, self.server_public, body), signature):
            return ("deny",)
        account.key, account.auth, self.dirty = public, "ed25519", True
        return ("ok", account)

    def _register_account(self, xuid, auth, key_bytes, wanted, title, sender, now, pushes=None):
        """Creates a new account subject to per-source rate caps and MAX_ACCOUNTS eviction, or returns None."""
        acct_src = account_source(sender)
        # The minute's cap counts attempts, to slow a flood; the day's counts accounts made,
        # so a refused attempt does not lock an address shared by real players out for the day.
        if (over(self.account_counts, acct_src, ACCOUNTS_PER_ADDRESS) or
                self.account_days.get(acct_src, 0) >= ACCOUNTS_PER_DAY):
            self.emit(LOG_INFO, f"logon refused xuid:{xuid:016x} hr=0x{E_FAIL:08x} reason=account-cap")
            return None
        if len(self.accounts) >= MAX_ACCOUNTS and not self.evict_account(now, pushes=pushes):
            self.emit(LOG_INFO, f"logon refused xuid:{xuid:016x} hr=0x{E_FAIL:08x} reason=table-full")
            return None
        given = self.taken_tag(wanted, xuid)  # a taken gamertag gets a digit
        if given is None:
            self.emit(LOG_INFO, f"logon refused xuid:{xuid:016x} hr=0x{E_FAIL:08x} reason=no-tag")
            return None
        account = Account(xuid, key_bytes, given, title, auth)
        account.ina = self.next_ina()  # the game's XNADDR uses it for both ina and inaOnline
        self.add_account(account)
        self.account_days[acct_src] = self.account_days.get(acct_src, 0) + 1
        self.registered += 1
        self.dirty = True
        return account

    def _logon(self, body, nonce, sender, now, req, xuid, digest, title, state, kid, length, tag, authenticate):
        """Common challenge validation, replay cache, registration and session activation for every logon kind."""
        key, used = (sender, nonce, body[:4]), None

        def logged(hresult, ina=bytes(4), given=bytes(0)):
            answers = [(LOGGED_HEAD + nonce +
                        LOGGED_BODY.pack(req, hresult, ina_bytes(ina), len(given), padded(given, 15)), sender)]
            if used is not None:
                # The one LOGON this nonce answers, as a hash: a registration's body holds the proof.
                self.challenges[key] = used + ((hashlib.sha256(body).digest(), answers),)
            return answers

        if xuid == 0 or length > 15:
            self.emit(LOG_DEBUG, f"logon refused xuid:{xuid:016x} hr=0x{E_INVALIDARG:08x} reason=invalid-arg")
            return logged(E_INVALIDARG)
        asked, issued, expires, first = self.challenges.get(key) or (0, b"", 0.0, None)
        if asked != xuid or expires <= now:
            self.emit(LOG_DEBUG, f"logon refused {self.xuid_label(xuid)} hr=0x{E_ACCESSDENIED:08x} reason=no-challenge")
            return logged(E_ACCESSDENIED)  # no challenge, as from a client that sends its proof unasked
        if first is not None:
            # A challenge is answered once, whatever came of its LOGON. That LOGON said again, as
            # a client does until it hears, gets the same answer while the nonce lasts; any other
            # is refused, so a captured LOGON is worth nothing from this socket or any other.
            if first[0] == hashlib.sha256(body).digest():
                return first[1]
            self.emit(LOG_DEBUG, f"logon refused {self.xuid_label(xuid)} hr=0x{E_ACCESSDENIED:08x} reason=challenge-reused")
            return logged(E_ACCESSDENIED)
        used = (asked, issued, expires)
        issued_at = expires - CHALLENGE_SECONDS  # issue_challenge set expires when it made the nonce
        pushes = []
        existing = self.accounts.get(xuid)
        outcome = authenticate(existing, issued, self.ed_nonce_cache.get(key))
        if outcome[0] == "drop":
            return []
        if outcome[0] == "deny":
            if existing is not None:
                self.emit(LOG_INFO, f"logon refused {self.label(existing)} hr=0x{E_ACCESSDENIED:08x} reason=bad-answer")
            else:
                self.emit(LOG_INFO, f"logon refused xuid:{xuid:016x} hr=0x{E_ACCESSDENIED:08x} reason=bad-proof")
            return logged(E_ACCESSDENIED)
        is_new = False
        old_tag = None
        if outcome[0] == "new":
            wanted = clean_tag(tag, length)
            account = self._register_account(xuid, outcome[1], outcome[2], wanted, title, sender, now, pushes=pushes)
            if account is None:
                return logged(E_FAIL)
            is_new = True
        else:
            account = outcome[1]
            if account.tag_replaceable:
                wanted = clean_tag(tag, length)
                if wanted != b"PLAYER" or name_banned(account.gamertag):
                    given = self.taken_tag(wanted, xuid)
                    if given is not None and given != account.gamertag:
                        old_tag = printable(account.gamertag).decode("ascii")
                        self.set_gamertag(account, given)
                        self.dirty = True
        was_online = account.xuid in self.online_accounts and online(account, now)
        old_endpoint, old_nonce, old_digest = account.endpoint, account.nonce, account.digest
        old_state, old_kid = account.state, account.kid
        if account.endpoint is not None and account.nonce != nonce:
            # Another socket nonce is another process at this account: the sessions
            # the old one hosted cannot be reached any more, and without this they
            # would outlive it as long as the new one heartbeats. A new source port
            # with the same nonce is a NAT rebind of the same process, which keeps them.
            _, ended_pushes = self.end_sessions(account, now, reason="relogon")
            pushes.extend(ended_pushes)
        if account.endpoint != sender or account.nonce != nonce:
            account.lan_endpoint = None  # another socket, maybe another network: its next LAN_ENDPOINT says
        if account.endpoint != sender:
            if account.endpoint is not None and self.by_endpoint.get(account.endpoint) is account:
                del self.by_endpoint[account.endpoint]
            account.endpoint = sender
        if account.nonce != nonce:
            account.nonce = nonce
        account.seen = now
        account.digest, account.title = digest, title
        account.state, account.kid = state, kid
        self.online_accounts.add(account.xuid)
        if old_tag is not None:
            self.emit(LOG_INFO, f"rename {old_tag} -> {self.label(account)}")
        if is_new:
            self.emit(LOG_INFO, f"logon {self.label(account)} new=1 build={self.build_short(digest)}")
        elif not was_online:
            self.emit(LOG_INFO, f"logon {self.label(account)} build={self.build_short(digest)}")
        elif old_nonce != nonce:
            self.emit(LOG_INFO, f"logon {self.label(account)} reason=new-socket build={self.build_short(digest)}")
        elif old_endpoint != sender:
            self.emit(LOG_INFO, f"logon {self.label(account)} reason=nat-rebind")
        elif old_digest != digest:
            self.emit(LOG_INFO, f"logon {self.label(account)} reason=build-change build={self.build_short(digest)}")
        elif (old_state, old_kid) != (state, kid):
            self.emit(LOG_DEBUG, f"presence {self.label(account)} state=0x{state:x} kid={kid.hex()}")
        if state & PRESENCE_SESSION:
            # Entering a real session leaves any slotless DOA TV watch cleanly without
            # advancing the waitlist until the host's SESSION_PUT updates open slots.
            pushes.extend(self.tv.unwatch(account.xuid, now, advance=False))
        self.keep_pair(account, now)
        if now > issued_at and key not in self.challenge_resent:  # NONCE out to this LOGON in: one round trip, timed by the server alone
            account.rtt_samples = account.rtt_samples[1 - RTT_SAMPLES:] + [max(1, min(1000, int((now - issued_at) * 1000)))]
        self.by_endpoint[sender] = account
        return logged(HRESULT_OK, account.ina, account.gamertag) + pushes

    def keep_pair(self, account, now):
        """A member's heartbeat keeps its pair with the host, which membership needs."""
        session = self.sessions.get(account.kid) if account.state & PRESENCE_SESSION else None
        if session is not None and account.xuid in session.members:
            # A member's heartbeat keeps its existing pairs with the host and current
            # session siblings alive, so host migration does not lose a long-lived pair.
            for member_xuid in session.members:
                if member_xuid == account.xuid:
                    continue
                pair = self.live_pairs.get(pair_key(account.xuid, member_xuid))
                if pair is not None:
                    pair.used = now

    def live_heartbeat(self, body, nonce, sender, now):
        """A logged-on account says it is still there, with no signature to check: only the socket that
        logged it on, with the same nonce, while it is online. Anything else is told to log on again."""
        req, xuid, state, kid = HEARTBEAT_BODY.unpack(body)
        me = self.online_at(sender, now)
        if me is None or me.xuid != xuid or me.nonce != nonce:
            return [(LOGGED_HEAD + nonce + LOGGED_BODY.pack(req, E_ACCESSDENIED, 0, 0, bytes(15)), sender)]
        me.seen = now
        me.state, me.kid = state, kid
        pushes = self.tv.unwatch(me.xuid, now, advance=False) if state & PRESENCE_SESSION else []
        self.keep_pair(me, now)
        return [(LOGGED_HEAD + nonce + LOGGED_BODY.pack(req, HRESULT_OK, ina_bytes(me.ina), len(me.gamertag),
                                                        padded(me.gamertag, 15)), sender)] + pushes

    def live_session_put(self, body, nonce, sender, now):
        req, kid, s0, s1, s2, s3, length = SESSION_PUT_BODY.unpack_from(body)
        attributes = body[SESSION_PUT_BODY.size:]
        me = self.online_at(sender, now)

        def ok(hresult, given=bytes(8), key=bytes(16)):
            return [(SESSION_OK_HEAD + nonce + SESSION_OK_BODY.pack(req, hresult, given, key), sender)]

        if me is None:
            self.emit(LOG_DEBUG, f"session put refused hr=0x{E_ACCESSDENIED:08x} reason=offline")
            return ok(E_ACCESSDENIED)
        if kid == bytes(8):
            if (len(self.sessions) >= MAX_SESSIONS or
                    len(self.sessions_by_host.get(me.xuid, ())) >= SESSIONS_PER_ACCOUNT):
                self.emit(LOG_INFO, f"session put refused host={self.label(me)} hr=0x{E_FAIL:08x} reason=session-cap")
                return ok(E_FAIL)
            while True:
                kid = self.random_bytes(8)
                if kid != bytes(8) and kid not in self.sessions:
                    break
            key = self.random_bytes(16)
            session = LiveSession(kid, key, me, me.digest, (s0, s1, s2, s3), attributes, now)
            self.add_session(session)
            self.emit(LOG_INFO, f"session create kid={session.kid.hex()} host={self.label(me)} "
                                f"slots={s0}/{s1}/{s2}/{s3} build={self.build_short(me.digest)}")
            return ok(HRESULT_OK, session.kid, session.key)
        session = self.sessions.get(kid)
        if session is None or session.host is not me:
            self.emit(LOG_INFO, f"session put refused host={self.label(me)} kid={kid.hex()} "
                                f"hr=0x{E_INVALIDARG:08x} reason=not-host")
            return ok(E_INVALIDARG)
        slots_changed = session.slots != [s0, s1, s2, s3]
        attrs_changed = session.attributes != bytes(attributes)
        session.update((s0, s1, s2, s3), attributes, now)
        session.tv.pending_join_xuid = None
        if not session.public_session:
            pushes = self.tv.on_session_deleted(session, now)
        else:
            pushes = self.tv.advance_waitlist(session, now)
        if slots_changed:
            self.emit(LOG_INFO, f"session update kid={session.kid.hex()} host={self.label(me)} "
                                f"slots={s0}/{s1}/{s2}/{s3}")
        elif attrs_changed:
            self.emit(LOG_DEBUG, f"session update kid={session.kid.hex()} host={self.label(me)} "
                                 f"slots={s0}/{s1}/{s2}/{s3} attrs=changed")
        else:
            self.emit(LOG_DEBUG, f"session update kid={session.kid.hex()} host={self.label(me)} "
                                 f"slots={s0}/{s1}/{s2}/{s3} unchanged=1")
        return ok(HRESULT_OK, session.kid, session.key) + pushes

    def live_session_del(self, body, nonce, sender, now):
        req, kid = SESSION_DEL_BODY.unpack(body)
        me = self.online_at(sender, now)
        session = self.sessions.get(kid)
        if me is None:
            self.emit(LOG_DEBUG, f"session del refused kid={kid.hex()} hr=0x{E_ACCESSDENIED:08x} reason=offline")
            return self.done(req, E_ACCESSDENIED, sender, nonce)
        if kid == bytes(8):
            # A runner that quits logs off: its sessions go, and friends see it offline at once.
            self.online_accounts.discard(me.xuid)
            pushes = self.tv.unwatch(me.xuid, now)
            _, ended_pushes = self.end_sessions(me, now, reason="logoff")
            pushes.extend(ended_pushes)
            del self.by_endpoint[me.endpoint]
            me.endpoint, me.lan_endpoint = None, None
            self.emit(LOG_INFO, f"logoff {self.label(me)} reason=explicit")
            return self.done(req, HRESULT_OK, sender, nonce) + pushes
        if session is None or session.host is not me:
            self.emit(LOG_INFO, f"session del refused host={self.label(me)} kid={kid.hex()} "
                                f"hr=0x{E_INVALIDARG:08x} reason=not-host")
            return self.done(req, E_INVALIDARG, sender, nonce)
        removed, closed_pushes = self.del_session(kid, now)
        self.emit(LOG_INFO, f"session delete kid={removed.kid.hex()} host={self.label(me)} members={len(removed.members)}")
        self.drop_session_invites([removed])
        return self.done(req, HRESULT_OK, sender, nonce) + closed_pushes

    def done(self, req, hresult, sender, nonce):
        return [(DONE_HEAD + nonce + DONE_BODY.pack(req, hresult), sender)]

    def result(self, req, hresult, sender, nonce, rows=()):
        """One RESULT per row; a single one saying total 0 when there is none."""
        rows = list(rows)[:MAX_RESULTS]
        if not rows:
            return [(RESULT_HEAD + nonce + RESULT_BODY.pack(req, hresult, 0, 0), sender)]
        head = RESULT_HEAD + nonce
        return [(head + RESULT_BODY.pack(req, hresult, index, len(rows)) + session.row(), sender)
                for index, session in enumerate(rows)]

    def live_search(self, body, nonce, sender, now):
        req, procedure, _length = SEARCH_BODY.unpack_from(body)
        me = self.online_at(sender, now)
        if me is None:
            return self.result(req, E_ACCESSDENIED, sender, nonce)
        # Quick Match sends the same procedure with every wildcard, so it still
        # lists every open session; only OptiMatch's own values narrow the list.
        wanted = search_wanted(body[SEARCH_BODY.size:]) if procedure == SEARCH_PROCEDURE else None
        rows, unordered = [], False
        for session in reversed(self.sessions.values()):  # newest first: sessions are added in born order
            if len(rows) >= MAX_RESULTS and session.born < rows[-1].born:
                break  # a full page, and what is left is older
            # effective_public_open(now): SEARCH lists public sessions with unreserved open slots.
            if (session.effective_public_open(now) > 0 and session.digest == me.digest and session.host is not me
                    and search_matches(session.search_slots, wanted)):
                if rows and session.born >= rows[-1].born:
                    unordered = True
                rows.append(session)
        if unordered:  # rows newest first already, unless some were born together
            rows.reverse()
            # Of sessions born together, one with a player and then a host with a lower round trip comes
            # first; the rest keep the order they were made in.
            rows.sort(key=lambda session: (-session.born, session.slots[0] == 0, session.host.rtt_ms is None,
                                           session.host.rtt_ms or 0))
        self.emit(LOG_DEBUG, f"search {self.label(me)} proc={procedure} results={len(rows)}")
        return self.result(req, HRESULT_OK, sender, nonce, rows)

    def live_find(self, body, nonce, sender, now):
        req, kid = FIND_BODY.unpack(body)
        me = self.online_at(sender, now)
        session = self.sessions.get(kid)
        if me is None:
            return self.result(req, E_ACCESSDENIED, sender, nonce)
        if session is None or not self.may_join(me, session, now):
            self.emit(LOG_DEBUG, f"find {self.label(me)} kid={kid.hex()} found=0")
            return self.result(req, E_INVALIDARG, sender, nonce)  # an invite-only session stays hidden
        self.emit(LOG_DEBUG, f"find {self.label(me)} kid={kid.hex()} found=1")
        return self.result(req, HRESULT_OK, sender, nonce, [session])

    def may_join(self, me, session, now=None):
        """A public slot is open (unreserved), me holds the waitlist reservation, me hosts it, or me holds a live invite.
        Presence is the client's word, so it never opens a session; FIND only joins, so a
        player already in it does not need it."""
        if session.host is me:
            return True
        if (now is not None and session.tv.reserved_xuid == me.xuid and session.tv.has_reservation(now)
                and session.slots[1] > 0):
            return True
        if (session.effective_public_open(now) > 0 if now is not None else session.public_open):
            return True
        invite = self.invites.get((session.host.xuid, me.xuid))
        return invite is not None and invite.kid == session.kid and invite.answer in (None, 1)

    def end_sessions(self, account, now=None, reason="end"):
        """Deletes the sessions an account hosts, as its logoff or a new socket ends them."""
        ended, pushes = [], []
        for kid in list(self.sessions_by_host.get(account.xuid, ())):
            session, closed_pushes = self.del_session(kid, now)
            ended.append(session)
            pushes.extend(closed_pushes)
            self.emit(LOG_INFO, f"session end kid={session.kid.hex()} host={self.label(account)} "
                                f"reason={reason} members={len(session.members)}")
        self.drop_session_invites(ended)
        return {session.kid for session in ended}, pushes

    def drop_session_invites(self, ended):
        """Deletes the invites to sessions that have ended; only a session's host invites to it."""
        gone = [key for session in ended for key in self.invites.naming(session.host.xuid)
                if key[0] == session.host.xuid and self.invites[key].kid == session.kid]
        for key in gone:
            del self.invites[key]
        self.dirty = self.dirty or bool(gone)

    def hosts_session(self, account):
        """True when the account hosts a Live session from SESSION_PUT that is still alive."""
        return bool(self.sessions_by_host.get(account.xuid))

    def live_pairs_at(self, address):
        """The Live pairs address opened; pairs others opened with its players do not count."""
        return self.live_pairs.by_opener.get(address, 0)

    def session_siblings(self, first, second, now):
        """True when both accounts are in one live session and each has a live pair with its host.

        The game's presence names the session it is in: XOnlineNotificationSetState's
        in-session bit and XNKID (0x2a1340, on logon and on each join), the key
        online_session_join sets on every join, which the client's heartbeat carries.
        A lobby's members then send to each other directly: the two fighters exchange
        lockstep and input, and a spectator subscribes to a fighter's state stream,
        and the host may not be fighting. Pairing with a host is not membership, so
        a stranger who only CONNECTed the host, or a member of the host's other
        session, does not qualify. The presence only finds the session: the server
        never sees a join, so both must be in the players the host's own game lists
        (MEMBERS), which a stranger naming the XNKID is not.
        """
        if not first.state & second.state & PRESENCE_SESSION or first.kid != second.kid:
            return False
        session = self.sessions.get(first.kid)
        if session is None or not {first.xuid, second.xuid} <= session.members:
            return False
        for member in (first, second):
            if member is session.host:
                continue
            pair = self.live_pairs.get(pair_key(member.xuid, session.host.xuid))
            if pair is None or now - pair.used > PAIR_SECONDS:
                return False
        return True

    def live_connect(self, body, nonce, sender, now):
        req, ina = CONNECT_BODY.unpack(body)
        target_ina = struct.pack(">I", ina)
        me = self.online_at(sender, now)
        other = self.by_ina.get(target_ina)
        if me is None:
            self.emit(LOG_DEBUG, f"connect refused from=offline to={self.ina_label(target_ina)} reason=caller-offline")
            return []
        if other is None:
            self.emit(LOG_INFO, f"connect refused {self.label(me)} -> {socket.inet_ntoa(target_ina)} reason=unknown-target")
            return []
        if other is me:
            self.emit(LOG_INFO, f"connect refused {self.label(me)} reason=self")
            return []
        if not online(other, now):
            self.emit(LOG_INFO, f"connect refused {self.label(me)} -> {self.label(other)} reason=target-offline")
            return []
        if other.digest != me.digest:
            self.emit(LOG_INFO, f"connect refused {self.label(me)} -> {self.label(other)} reason=build-mismatch")
            return []
        if over(self.connect_counts, source(sender), CONNECTS_PER_SECOND):
            self.log_cap("connect", me)
            return []
        key = pair_key(me.xuid, other.xuid)
        pair = self.live_pairs.get(key)
        hosting = self.hosts_session(other)
        fresh = pair is None or now - pair.used > PAIR_SECONDS
        # An address is the other player's to learn only when they host a Live
        # session, when they connected here first (a joiner may connect back),
        # or when both are in the same live session.
        sibling = not hosting and self.session_siblings(me, other, now)
        if fresh and not hosting and not sibling:
            self.emit(LOG_INFO, f"connect refused {self.label(me)} -> {self.label(other)} reason=not-host-or-sibling")
            return []
        # The session bounds its members' pairs, so players behind one router
        # in one lobby do not use up the address's cap on each other.
        if key not in self.live_pairs and not sibling and self.live_pairs_at(source(sender)) >= PAIRS_PER_ADDRESS:
            self.log_cap("pair", me)
            self.emit(LOG_DEBUG, f"connect refused {self.label(me)} -> {self.label(other)} reason=pair-cap")
            return []
        if fresh:
            pair = self.live_pairs[key] = LivePair(now, self.random_bytes(8), None if sibling else source(sender))
        elif hosting or sibling:
            pair.used = now  # a CONNECT to a host or current session sibling keeps the pair alive
        became_met = False
        if pair.met is None:
            pair.connected.add(me.xuid)
            if len(pair.connected) == 2:
                pair.met = now  # the first time both connected, which a repeat must not push later
                became_met = True
        met = frozenset(key)
        # Fixed per pair, so a repeat cannot push it later, but a rematch can. Only a live new time
        # moves it to the end, keeping met oldest first for sweep(); an expired one is never reinserted.
        if pair.met is not None and now - pair.met <= MET_SECONDS and self.met.get(met) != pair.met:
            self.met.pop(met, None)
            self.met[met] = pair.met
        self.connects += 1
        mode = "relay" if (self.relay_only or ipv6(me.endpoint) != ipv6(other.endpoint)) else "direct"
        if fresh:
            reason = "host" if hosting else "sibling"
            self.emit(LOG_INFO, f"connect {self.label(me)} -> {self.label(other)} mode={mode} reason={reason}")
        elif became_met:
            self.emit(LOG_INFO, f"connect {self.label(me)} -> {self.label(other)} mode={mode} reason=met")
        else:
            self.emit(LOG_DEBUG, f"connect repeat {self.label(me)} -> {self.label(other)} mode={mode}")

        def intro(target, peer_account):
            # Mixed IPv4/IPv6 pairs cannot punch directly, so the relay bridges them; an IPv4
            # target always gets LPEER (also compatible with clients predating LPEER6).
            target_v6, peer_v6 = ipv6(target.endpoint), ipv6(peer_account.endpoint)
            use_relay = int(self.relay_only or target_v6 != peer_v6)
            ina = ina_bytes(peer_account.ina)
            if not target_v6:
                public = bytes(6) if use_relay else endpoint(peer_account.endpoint)
                same_router = (not use_relay and target.endpoint[0] == peer_account.endpoint[0]
                               and not cgnat_ipv4(target.endpoint[0]))
                lan = peer_account.lan_endpoint if same_router and peer_account.lan_endpoint else bytes(6)
                return (LPEER_HEAD + target.nonce + LPEER_BODY.pack(ina, public, lan, pair.token, use_relay),
                        target.endpoint)
            family, address, port = (0, bytes(16), 0) if use_relay else (
                6, ipv6_bytes(peer_account.endpoint[0]), peer_account.endpoint[1])
            return (LPEER6_HEAD + target.nonce + LPEER6_BODY.pack(ina, family, address, port, 0, bytes(16), 0,
                                                                  pair.token, use_relay), target.endpoint)

        answers = [intro(me, other)]
        if other.endpoint != sender:
            answers.append(intro(other, me))
        return answers

    def live_friends(self, body, nonce, sender, now):
        req = FRIENDS_BODY.unpack(body)[0]
        me = self.online_at(sender, now)
        if me is None:
            return self.friend_rows(req, sender, nonce, [])
        rows = [self.friend_row(me, xuid, now) for xuid in self.related(me.xuid)]
        return self.friend_rows(req, sender, nonce, rows)

    def related(self, xuid):
        """Accepted friends and pending requests, in one stable order."""
        return sorted(self.friends.get(xuid, set()) |
                      {other for key in self.requests.naming(xuid) for other in key if other != xuid})

    def friend_rows(self, req, sender, nonce, rows):
        rows = rows[:MAX_FRIENDS]
        if not rows:
            return [(FRIEND_HEAD + nonce + FRIEND_BODY.pack(req, 0, 0, 0, bytes(16), 0, 0, bytes(8)), sender)]
        answers = []
        for index, row in enumerate(rows):
            answers.append((FRIEND_HEAD + nonce + FRIEND_BODY.pack(req, index, len(rows), *row), sender))
        return answers

    def friend_row(self, me, xuid, now):
        other = self.accounts.get(xuid)
        flags = 0
        if other is not None:
            if online(other, now):
                flags |= FRIEND_ONLINE
                if other.state & PRESENCE_SESSION:
                    flags |= FRIEND_PLAYING
                    session = self.sessions.get(other.kid)
                    if session is not None and session.open and self.may_join(me, session, now):
                        flags |= FRIEND_JOINABLE
                elif other.spectating_kid in self.sessions:
                    flags |= FRIEND_SPECTATING
            if (me.xuid, xuid) in self.requests:
                flags |= FRIEND_SENT_REQUEST
            if (xuid, me.xuid) in self.requests:
                flags |= FRIEND_RECEIVED_REQUEST
            invite = self.invites.get((me.xuid, xuid))
            if invite is not None and invite.answer is None:
                flags |= FRIEND_SENT_INVITE
            elif invite is not None:
                flags |= FRIEND_INVITE_ACCEPTED if invite.answer == 1 else FRIEND_INVITE_REJECTED
            invite = self.invites.get((xuid, me.xuid))
            if invite is not None and invite.answer is None:
                flags |= FRIEND_RECEIVED_INVITE
        if other is not None and other.state & PRESENCE_SESSION:
            kid = other.kid
        elif other is not None and online(other, now) and other.spectating_kid in self.sessions:
            kid = other.spectating_kid
        else:
            kid = bytes(8)
        return (xuid, padded(other.gamertag if other is not None else b"", 16), flags,
                other.title if other is not None else 0, kid)

    def live_friend_op(self, body, nonce, sender, now):
        req, op, xuid, answer, kid = FRIEND_OP_BODY.unpack(body)
        me = self.online_at(sender, now)
        if me is None:
            self.emit(LOG_DEBUG, f"friend op refused op={op} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_ACCESSDENIED:08x} reason=offline")
            return self.done(req, E_ACCESSDENIED, sender, nonce)
        other = self.accounts.get(xuid)
        if xuid == 0 or xuid == me.xuid or other is None:
            self.emit(LOG_INFO, f"friend op refused {self.label(me)} op={op} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_INVALIDARG:08x} reason=invalid-target")
            return self.done(req, E_INVALIDARG, sender, nonce)
        pushes = []
        if op == 1:  # request
            if self.are_friends(me.xuid, xuid):
                return self.done(req, HRESULT_OK, sender, nonce)
            if (xuid, me.xuid) in self.requests:
                del self.requests[(xuid, me.xuid)]
                self.add_friend(me.xuid, xuid)
            else:
                if (me.xuid, xuid) not in self.requests and self.requests.sent_by(me.xuid) >= MAX_FRIENDS:
                    self.emit(LOG_INFO, f"friend op refused {self.label(me)} op={op} target={self.label(other)} "
                                        f"hr=0x{E_FAIL:08x} reason=limit")
                    return self.done(req, E_FAIL, sender, nonce)
                self.requests[(me.xuid, xuid)] = now
            self.dirty = True
            self.emit(LOG_DEBUG, f"friend op {self.label(me)} op=request target={self.label(other)}")
            pushes = self.push(xuid, 1, me.xuid, bytes(8), now)
        elif op == 2:  # answer a request
            if (xuid, me.xuid) not in self.requests or answer > 2:
                self.emit(LOG_INFO, f"friend op refused {self.label(me)} op={op} target={self.label(other)} "
                                    f"hr=0x{E_INVALIDARG:08x} reason=no-request")
                return self.done(req, E_INVALIDARG, sender, nonce)
            del self.requests[(xuid, me.xuid)]
            if answer == 1:
                self.add_friend(me.xuid, xuid)
            self.dirty = True
            self.emit(LOG_DEBUG, f"friend op {self.label(me)} op=answer target={self.label(other)} answer={answer}")
            pushes = self.push(xuid, 1, me.xuid, bytes(8), now)
        elif op == 3:  # remove
            self.drop_friend(me.xuid, xuid)
            self.requests.pop((me.xuid, xuid), None)
            self.requests.pop((xuid, me.xuid), None)
            self.invites.pop((me.xuid, xuid), None)
            self.invites.pop((xuid, me.xuid), None)
            self.dirty = True
            self.emit(LOG_DEBUG, f"friend op {self.label(me)} op=remove target={self.label(other)}")
            pushes = self.push(xuid, 1, me.xuid, bytes(8), now)
        elif op == 4:  # game invite
            session = self.sessions.get(kid)
            if session is None or session.host is not me:
                self.emit(LOG_INFO, f"friend op refused {self.label(me)} op=invite target={self.label(other)} "
                                    f"kid={kid.hex()} hr=0x{E_INVALIDARG:08x} reason=not-host")
                return self.done(req, E_INVALIDARG, sender, nonce)
            if (me.xuid, xuid) not in self.invites and self.invites.sent_by(me.xuid) >= MAX_FRIENDS:
                self.emit(LOG_INFO, f"friend op refused {self.label(me)} op=invite target={self.label(other)} "
                                    f"hr=0x{E_FAIL:08x} reason=limit")
                return self.done(req, E_FAIL, sender, nonce)
            self.invites[(me.xuid, xuid)] = Invite(kid, None, now)
            self.dirty = True
            self.emit(LOG_INFO, f"invite {self.label(me)} -> {self.label(other)} kid={kid.hex()}")
            pushes = self.push(xuid, 2, me.xuid, kid, now)
        elif op == 5:  # revoke an invite
            invite = self.invites.get((me.xuid, xuid))
            if invite is None or invite.answer is not None:
                self.emit(LOG_INFO, f"friend op refused {self.label(me)} op=revoke target={self.label(other)} "
                                    f"hr=0x{E_INVALIDARG:08x} reason=no-invite")
                return self.done(req, E_INVALIDARG, sender, nonce)
            del self.invites[(me.xuid, xuid)]
            self.dirty = True
            self.emit(LOG_INFO, f"invite revoke {self.label(me)} -> {self.label(other)} kid={invite.kid.hex()}")
            pushes = self.push(xuid, 1, me.xuid, bytes(8), now)
        elif op == 6:  # answer an invite
            invite = self.invites.get((xuid, me.xuid))
            if invite is None or invite.answer is not None or answer > 2 or (kid != bytes(8) and kid != invite.kid):
                self.emit(LOG_INFO, f"friend op refused {self.label(me)} op=answer-invite target={self.label(other)} "
                                    f"hr=0x{E_INVALIDARG:08x} reason=no-invite")
                return self.done(req, E_INVALIDARG, sender, nonce)
            invite.answer, invite.seen = answer, now
            self.invites[(xuid, me.xuid)] = invite  # to the end, as the newest seen
            self.dirty = True
            self.emit(LOG_INFO, f"invite answer {self.label(me)} -> {self.label(other)} "
                                f"kid={invite.kid.hex()} answer={answer}")
            pushes = self.push(xuid, 3, me.xuid, invite.kid, now)
        else:
            self.emit(LOG_INFO, f"friend op refused {self.label(me)} op={op} target={self.label(other)} "
                                f"hr=0x{E_INVALIDARG:08x} reason=unknown-op")
            return self.done(req, E_INVALIDARG, sender, nonce)
        return self.done(req, HRESULT_OK, sender, nonce) + pushes

    def are_friends(self, first, second):
        return second in self.friends.get(first, set())

    def add_friend(self, first, second):
        self.friends.setdefault(first, set()).add(second)
        self.friends.setdefault(second, set()).add(first)

    def drop_friend(self, first, second):
        for one, other in ((first, second), (second, first)):
            others = self.friends.get(one)
            if others is not None:
                others.discard(other)
                if not others:
                    del self.friends[one]

    def push(self, xuid, kind, source, kid, now):
        """An unsolicited PUSH to a player who is online, from another account."""
        target = self.accounts.get(xuid)
        if target is None or not online(target, now):
            return []
        self.pushes += 1
        return [(PUSH_HEAD + target.nonce + PUSH_BODY.pack(kind, source, kid), target.endpoint)]

    def live_mutes(self, body, nonce, sender, now):
        req = MUTES_BODY.unpack(body)[0]
        me = self.online_at(sender, now)
        if me is None:
            return [(MUTELIST_HEAD + nonce + MUTELIST_BODY.pack(req, E_ACCESSDENIED, 0), sender)]
        mutes = sorted(self.mutes.get(me.xuid, set()))[:MAX_MUTELIST]
        answer = MUTELIST_HEAD + nonce + MUTELIST_BODY.pack(req, HRESULT_OK, len(mutes))
        return [(answer + b"".join(struct.pack(">Q", xuid) for xuid in mutes), sender)]

    def live_feedback(self, body, nonce, sender, now):
        req, xuid, kind = FEEDBACK_BODY.unpack(body)
        me = self.online_at(sender, now)
        if me is None:
            self.emit(LOG_DEBUG, f"feedback refused target={self.xuid_label(xuid)} hr=0x{E_ACCESSDENIED:08x} reason=offline")
            return self.done(req, E_ACCESSDENIED, sender, nonce)
        if xuid == 0 or xuid not in self.accounts:
            self.emit(LOG_INFO, f"feedback refused {self.label(me)} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_INVALIDARG:08x} reason=unknown-target")
            return self.done(req, E_INVALIDARG, sender, nonce)
        kinds = self.feedback_kinds.get(xuid, ())
        if kind not in kinds and len(kinds) >= MAX_FEEDBACK_KINDS:
            self.emit(LOG_INFO, f"feedback refused {self.label(me)} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_INVALIDARG:08x} reason=kind-cap")
            return self.done(req, E_INVALIDARG, sender, nonce)  # a new type past the target's cap
        # Senders are kept in the store: a repeat from one sender, or a full set, changes nothing.
        senders = self.feedback.setdefault((xuid, kind), set())
        if me.xuid not in senders and len(senders) < MAX_FEEDBACK_COUNT:
            senders.add(me.xuid)
            self.feedback_kinds.setdefault(xuid, set()).add(kind)
            self.dirty = True
        self.emit(LOG_DEBUG, f"feedback {self.label(me)} -> {self.xuid_label(xuid)} type={kind}")
        return self.done(req, HRESULT_OK, sender, nonce)

    def live_stat_write(self, body, nonce, sender, now):
        req, board, xuid, count = STAT_WRITE_BODY.unpack_from(body)
        me = self.online_at(sender, now)
        if me is None:
            self.emit(LOG_DEBUG, f"stat write refused board={board} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_ACCESSDENIED:08x} reason=offline")
            return self.done(req, E_ACCESSDENIED, sender, nonce)
        target = self.accounts.get(xuid)
        met = self.met.get(frozenset((me.xuid, xuid)))
        if target is None or (xuid != me.xuid and (met is None or now - met > MET_SECONDS)):
            reason = "unknown-target" if target is None else "not-met"
            self.emit(LOG_INFO, f"stat write refused {self.label(me)} board={board} target={self.xuid_label(xuid)} "
                                f"hr=0x{E_ACCESSDENIED:08x} reason={reason}")
            return self.done(req, E_ACCESSDENIED, sender, nonce)  # one's own or a paired player's
        stats = self.stats.get((board, xuid), {})
        incoming = {}
        for index in range(count):
            stat_id, kind, value = STAT_ITEM.unpack_from(body, STAT_WRITE_BODY.size + index * STAT_ITEM.size)
            if kind not in (1, 2, 3) or not sortable_stat((kind, value)):
                self.emit(LOG_INFO, f"stat write refused {self.label(me)} board={board} target={self.label(target)} "
                                    f"hr=0x{E_INVALIDARG:08x} reason=bad-stat")
                return self.done(req, E_INVALIDARG, sender, nonce)
            incoming[stat_id] = (kind, value)
        if not incoming:
            # The game sends an empty record for a board it has nothing on. It
            # changes nothing and must not take one of the account's MAX_BOARDS:
            # a row is a record, and a player with none reads as no data.
            return self.done(req, HRESULT_OK, sender, nonce)
        if len(set(stats) | set(incoming)) > MAX_STATS:
            self.emit(LOG_INFO, f"stat write refused {self.label(me)} board={board} target={self.label(target)} "
                                f"hr=0x{E_FAIL:08x} reason=stat-cap")
            return self.done(req, E_FAIL, sender, nonce)
        if (board, xuid) not in self.stats and len(self.boards_of.get(xuid, ())) >= MAX_BOARDS:
            self.emit(LOG_INFO, f"stat write refused {self.label(me)} board={board} target={self.label(target)} "
                                f"hr=0x{E_INVALIDARG:08x} reason=board-cap")
            return self.done(req, E_INVALIDARG, sender, nonce)  # a new board past the account's cap
        totals = self.summed.get(board)
        if totals is not None:
            for stat_id, stat in incoming.items():
                if stat_id < SUMMED_STATS:
                    totals[stat_id] += summed_share(stat) - summed_share(stats.get(stat_id, (1, 0)))
        self.stats.setdefault((board, xuid), {}).update(incoming)
        self.stats_by_board.setdefault(board, set()).add(xuid)
        self.boards_of.setdefault(xuid, set()).add(board)
        self.rankings.pop(board, None)
        self.dirty = True
        self.emit(LOG_DEBUG, f"stat write {self.label(me)} board={board} target={self.label(target)} count={len(incoming)}")
        return self.done(req, HRESULT_OK, sender, nonce)

    def board_ranking(self, board):
        """(rank, XUID) from the highest score down, cached."""
        return self.board_tally(board)[0]

    def board_tally(self, board):
        """The board's ranking and XUID to rank, cached until that board is written.

        A board ranks by its score stat, STAT_RATING (-2), which the game writes on
        every ranking board. The lowest id was ranked before and that is a profile
        byte, not a score. A row whose write carried no score still appears, after
        every scored row, by its lowest id as before."""
        cached = self.rankings.pop(board, None)
        if cached is not None:
            self.rankings[board] = cached  # most recently used last
            return cached
        rows = []
        for xuid in self.stats_by_board.get(board, ()):
            stats = self.stats.get((board, xuid))
            if not stats or xuid not in self.accounts:
                continue
            if STAT_RATING in stats:
                rows.append((0, -stat_number(stats[STAT_RATING]), xuid))
            else:
                rows.append((1, -stat_number(stats[min(stats)]), xuid))
        if not rows:
            return EMPTY_TALLY
        rows.sort()  # scored rows first, highest score first, then the lower XUID
        ranking = [(rank + 1, row[2]) for rank, row in enumerate(rows)]
        cached = (ranking, {xuid: rank for rank, xuid in ranking})
        if len(self.rankings) >= MAX_RANKINGS:
            del self.rankings[next(iter(self.rankings))]  # the least recently used
        self.rankings[board] = cached
        return cached

    def stat_row(self, req, board, xuid, tally, index, total, hresult=HRESULT_OK, rank=None):
        """One row, one packet: 43 body bytes plus 11 per stat, 747 at most.

        STAT_READ and LEADERS already answer one row per packet (index and
        total track them), so a 61-stat group-7 row needs no split. A row with
        no stats is the no-data shape: the game reads a stat entry left at
        type 0 as nothing (ranking_row_to_profile_counters 0x29b590)."""
        ranking, ranks = tally
        if rank is None:
            rank = ranks.get(xuid, 0)
        stats = self.stats.get((board, xuid), {})
        account = self.accounts.get(xuid)
        items = sorted(stats.items())[:MAX_STATS]
        body = bytearray(STATROW_BODY.size + len(items) * STAT_ITEM.size)
        STATROW_BODY.pack_into(body, 0, req, hresult, index, total, len(ranking), xuid,
                               padded(account.gamertag if account is not None else b"", 16), rank, len(items))
        for offset, (stat_id, (kind, value)) in enumerate(items):
            STAT_ITEM.pack_into(body, STATROW_BODY.size + offset * STAT_ITEM.size, stat_id, kind, value)
        return bytes(body)

    def stat_rows(self, req, board, xuids, sender, nonce, hresult=HRESULT_OK, tally=None):
        if tally is None:
            tally = self.board_tally(board)
        prefix = STATROW_HEAD + nonce
        if not xuids:
            return [(prefix + self.stat_row(req, board, 0, tally, 0, 0, hresult), sender)]
        return [(prefix + self.stat_row(req, board, xuid, tally, index, len(xuids), hresult),
                 sender) for index, xuid in enumerate(xuids)]

    def live_stat_read(self, body, nonce, sender, now):
        req, board, count = STAT_READ_BODY.unpack_from(body)
        me = self.online_at(sender, now)
        if me is None:
            return self.stat_rows(req, board, [], sender, nonce, E_ACCESSDENIED, EMPTY_TALLY)
        xuids = struct.unpack_from(f">{count}Q", body, STAT_READ_BODY.size)
        self.emit(LOG_DEBUG, f"stat read {self.label(me)} board={board} count={len(xuids)}")
        return self.stat_rows(req, board, xuids, sender, nonce)

    def live_leaders(self, body, nonce, sender, now):
        req, board, pivot, first, count = LEADERS_BODY.unpack(body)
        me = self.online_at(sender, now)
        if me is None:
            return self.stat_rows(req, board, [], sender, nonce, E_ACCESSDENIED, EMPTY_TALLY)
        if board in SUMMED_BOARDS and count:  # no row capacity gets the empty answer
            self.emit(LOG_DEBUG, f"leaders {self.label(me)} board={board} summed=1")
            return [(STATROW_HEAD + nonce + self.summed_row(req, board, first), sender)]
        tally = ranking, ranks = self.board_tally(board)
        if count and pivot != 0 and pivot not in ranks and board in RECORD_BOARDS:
            # A player with no row on a record board still gets their own empty
            # row, at the end of it. The game asks for its row this way, and with
            # no row live_ranking_record_is_new_best (0x2b4ca0) answers 4 and its
            # record is never written; with one it compares a zero score and
            # writes. The row has no stats, which the game reads as no data. The
            # other boards' pages would list it as a player with 0 points.
            self.emit(LOG_DEBUG, f"leaders {self.label(me)} board={board} rows=1 record-empty=1")
            return [(STATROW_HEAD + nonce + self.stat_row(req, board, pivot, tally, 0, 1,
                                                          rank=len(ranking) + 1), sender)]
        start = ranks.get(pivot, 0) if pivot != 0 else 0
        if start == 0:
            start = max(first, 1)
        rows = [xuid for _, xuid in ranking[start - 1:start - 1 + min(count, MAX_LEADERS)]]  # rank r is at r - 1
        self.emit(LOG_DEBUG, f"leaders {self.label(me)} board={board} rows={len(rows)}")
        return self.stat_rows(req, board, rows, sender, nonce, tally=tally)

    def summed_row(self, req, board, first):
        """Rank 1 of a summed board: each stat of every row on its source board
        added up, dated now as the admin page dated its upload
        (live_ranking_page_upload_own_row 0x2b6140). Every rank past 1 is empty."""
        source = SUMMED_BOARDS[board]
        totals = self.summed.get(source)
        if totals is None:
            totals = [0] * SUMMED_STATS
            for xuid in self.stats_by_board.get(source, ()):
                stats = self.stats.get((source, xuid), {})
                if xuid not in self.accounts:
                    continue
                for stat_id in range(SUMMED_STATS):
                    totals[stat_id] += summed_share(stats.get(stat_id, (1, 0)))
            self.summed[source] = totals
        total = 1 if any(totals) else 0
        if total == 0 or max(first, 1) != 1:
            return STATROW_BODY.pack(req, HRESULT_OK, 0, 0, total, 0, padded(b"", 16), 0, 0)
        when = time.gmtime(self.wall())
        items = [(stat_id, 1, min(value, 0x7FFFFFFF)) for stat_id, value in enumerate(totals)]  # a LONG each
        items.append((STAT_DATE, 2, (when.tm_year << 16 | when.tm_mon << 8 | when.tm_mday) << 32 |
                      when.tm_hour << 16 | when.tm_min))
        items.append((STAT_RATING, 2, ((((when.tm_year * 100 + when.tm_mon) * 100 + when.tm_mday) * 100 +
                                        when.tm_hour) * 100 + when.tm_min) * 100 + when.tm_sec))  # YYYYMMDDhhmmss
        body = STATROW_BODY.pack(req, HRESULT_OK, 0, 1, 1, 0, padded(b"", 16), 1, len(items))
        return body + b"".join(STAT_ITEM.pack(*item) for item in items)

    # --store: accounts and what outlives the process, in one JSON file.

    def load(self):
        return matchmaker_store.load_document(self, self.store)

    def document(self, now=None):
        return matchmaker_store.build_document(self, now)

    def maybe_save(self, now):
        if self.store is None or not self.dirty or self.store_unreadable or now - self.stored < STORE_SECONDS:
            return
        self.save(now)

    def save(self, now=None):
        """Writes the store now, on this thread; serve() writes it off the event loop with save_store.
        Returns True when nothing needed writing or the write succeeded."""
        if self.store is None or not self.dirty:
            return True
        if self.store_unreadable:
            return False
        if matchmaker_store.write_snapshot(self.store, matchmaker_store.snapshot_state(self, now)):
            self.dirty = False
            self.server_key_stored = self.server_seed
            if now is not None:
                self.stored = now
            return True
        return False

    def live_status(self, now):
        """One log line of Live counts, without a name, XUID or address; the relay counts restart after it."""
        line = (f"live: accounts {len(self.accounts)}, online {sum(1 for account in self.accounts.values() if online(account, now))}, "
                f"sessions {len(self.sessions)}, spectators {self.tv.spectator_count}, connects {self.connects}, pushes {self.pushes}, "
                f"friends {sum(len(others) for others in self.friends.values()) // 2}, "
                f"requests {len(self.requests)}, invites {len(self.invites)}, "
                f"mutes {sum(len(mutes) for mutes in self.mutes.values())}, "
                f"stats {len(self.stats)}, feedback {sum(len(senders) for senders in self.feedback.values())}, "
                f"pairs {len(self.live_pairs)}, cache {len(self.live_cache)} ({self.cache_bytes // 1024} KiB), "
                f"relayed {self.relayed} ({self.relayed_bytes // 1024} KiB), over the cap {self.over_cap}, "
                f"bad cookies {self.bad_cookies}")
        self.relayed = self.relayed_bytes = self.over_cap = self.bad_cookies = 0
        self.cap_logged.clear()
        return line


# Request size checks, before any state is read. A malformed packet gets no answer.
def _fixed_body(size):
    return lambda body: len(body) == size


def _bounded_body(size, offset, maximum):
    return lambda body: len(body) == size and body[offset] <= maximum


def _u16_tail(head_size, maximum):
    def check(body):
        if len(body) < head_size:
            return False
        length = struct.unpack_from(">H", body, head_size - 2)[0]
        return length <= maximum and head_size + length == len(body)
    return check


def _u8_items(head_size, maximum, item_size):
    def check(body):
        if len(body) < head_size:
            return False
        count = body[head_size - 1]
        return count <= maximum and head_size + count * item_size == len(body)
    return check


live_members_ok = _u8_items(MEMBERS_BODY.size, MAX_MEMBERS, 8)
live_stat_read_ok = _u8_items(STAT_READ_BODY.size, MAX_READ_STATS, 8)

def live_chat_ok(body):
    if len(body) < CHAT_BODY.size:
        return False
    length = body[CHAT_BODY.size - 1]
    return 1 <= length <= MAX_CHAT and len(body) == CHAT_BODY.size + length


LIVE_HANDLERS = {CHALLENGE: Matchmaker.live_challenge, LOGON: Matchmaker.live_logon,
                 SESSION_PUT: Matchmaker.live_session_put, SESSION_DEL: Matchmaker.live_session_del,
                 SEARCH: Matchmaker.live_search, FIND: Matchmaker.live_find, CONNECT: Matchmaker.live_connect,
                 FRIENDS: Matchmaker.live_friends, FRIEND_OP: Matchmaker.live_friend_op, MUTES: Matchmaker.live_mutes,
                 FEEDBACK: Matchmaker.live_feedback, STAT_WRITE: Matchmaker.live_stat_write,
                 STAT_READ: Matchmaker.live_stat_read, LEADERS: Matchmaker.live_leaders,
                 MEMBERS: Matchmaker.live_members, LAN_ENDPOINT: Matchmaker.live_lan_endpoint,
                 ED_CHALLENGE: Matchmaker.live_ed_challenge, ED_LOGON: Matchmaker.live_ed_logon,
                 HEARTBEAT: Matchmaker.live_heartbeat, ED_UPGRADE: Matchmaker.live_ed_upgrade,
                 CHAT: Matchmaker.live_chat, TV_LIST: Matchmaker.live_tv_list,
                 TV_WATCH: Matchmaker.live_tv_watch, TV_LOBBY_STATE: Matchmaker.live_tv_lobby_state}
# STAT_WRITE at MAX_STAT_WRITE (64) is 721 body bytes (743 on the wire), inside MAX_PACKET.
LIVE_CHECKS = {CHALLENGE: _fixed_body(CHALLENGE_BODY.size),
               LOGON: _bounded_body(LOGON_BODY.size, LOGON_BODY.size - 16, 15),
               SESSION_PUT: _u16_tail(SESSION_PUT_BODY.size, MAX_ATTRIBUTES),
               SESSION_DEL: _fixed_body(SESSION_DEL_BODY.size),
               SEARCH: _u16_tail(SEARCH_BODY.size, MAX_FILTERS),
               FIND: _fixed_body(FIND_BODY.size),
               CONNECT: _fixed_body(CONNECT_BODY.size),
               FRIENDS: _fixed_body(4),
               FRIEND_OP: _fixed_body(FRIEND_OP_BODY.size),
               MUTES: _fixed_body(4),
               FEEDBACK: _fixed_body(FEEDBACK_BODY.size),
               STAT_WRITE: _u8_items(STAT_WRITE_BODY.size, MAX_STAT_WRITE, STAT_ITEM.size),
               STAT_READ: live_stat_read_ok,
               LEADERS: _bounded_body(LEADERS_BODY.size, LEADERS_BODY.size - 1, MAX_LEADERS),
               MEMBERS: live_members_ok,
               LAN_ENDPOINT: _fixed_body(LAN_ENDPOINT_BODY.size),
               ED_CHALLENGE: _fixed_body(ED_CHALLENGE_BODY.size),
               ED_LOGON: _bounded_body(ED_LOGON_BODY.size, ED_LOGON_BODY.size - 16, 15),
               HEARTBEAT: _fixed_body(HEARTBEAT_BODY.size),
               ED_UPGRADE: _bounded_body(ED_UPGRADE_BODY.size, ED_UPGRADE_BODY.size - 16, 15),
               CHAT: live_chat_ok, **TV_CHECKS}


class Server(asyncio.DatagramProtocol):
    def __init__(self, matchmaker, dual_stack=False):
        self.matchmaker = matchmaker
        self.loop = asyncio.get_running_loop()
        self.dual_stack = dual_stack  # an AF_INET6 socket, which reaches IPv4 players as ::ffff:a.b.c.d

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, sender):
        # Scoped link-local IPv6 addresses cannot be introduced over LPEER6 or replied to without scope.
        if (len(sender) >= 4 and sender[3] != 0) or "%" in sender[0]:
            return
        for packet, target in self.matchmaker.handle(data, normalize_sender(sender), self.loop.time()):
            if self.dual_stack:
                # Windows' proactor drops a 2-tuple to an IPv6 socket's peer.
                target = (target[0] if ipv6(target) else "::ffff:" + target[0], target[1], 0, 0)
            self.transport.sendto(packet, target)


def bind_udp(address, port, dual_stack=False):
    """A UDP socket bound to address. An IPv6 one also takes IPv4 where the OS lets
    IPV6_V6ONLY be turned off; dual_stack makes that a requirement."""
    family = socket.AF_INET6 if ":" in address else socket.AF_INET
    sock = socket.socket(family, socket.SOCK_DGRAM)
    try:
        if family == socket.AF_INET6:
            try:
                sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
            except (AttributeError, OSError):
                if dual_stack:
                    raise OSError("no dual-stack socket")
        sock.bind((address, port))
    except BaseException:
        sock.close()
        raise
    return sock


async def save_store(matchmaker, lock, now):
    """Saves the store without stalling the packets: the snapshot is made here, the file written in a thread."""
    async with lock:
        if matchmaker.store is None or not matchmaker.dirty or matchmaker.store_unreadable:
            return
        snapshot = matchmaker_store.snapshot_state(matchmaker, now)
        matchmaker.dirty = False  # a change during the write sets it again
        if await asyncio.to_thread(matchmaker_store.write_snapshot, matchmaker.store, snapshot):
            matchmaker.server_key_stored = snapshot["server_key"]
            matchmaker.stored = now
        else:
            matchmaker.dirty = True


async def save_loop(matchmaker, lock, stop, transport=None):
    """Saves a changed store every STORE_SECONDS and runs 1 s sweeps for DOA TV timers, until stop is set."""
    loop = asyncio.get_running_loop()
    while True:
        try:
            await asyncio.wait_for(stop.wait(), 1.0)
            return
        except asyncio.TimeoutError:
            pass
        now = loop.time()
        if transport is not None and now - matchmaker.swept >= 1.0:
            for packet, target in matchmaker.sweep(now):
                transport.sendto(packet, target)
        if matchmaker.dirty and now - matchmaker.stored >= STORE_SECONDS:
            await save_store(matchmaker, lock, now)


async def serve(address, port, relay_only, status_seconds, store=None, log_level="info"):
    """Serves on address, or with None on IPv6 and IPv4 at once ("::"), falling back to
    "0.0.0.0" on a host without a dual-stack socket."""
    loop = asyncio.get_running_loop()
    log = (lambda line: print(line, flush=True)) if log_level != "none" else None
    matchmaker = Matchmaker(relay_only=relay_only, store=store, inline_save=False, log=log, log_level=log_level)
    if matchmaker.store_unreadable:
        raise RuntimeError(f"refusing to overwrite unreadable store {store}")
    if store and not matchmaker.save(loop.time()):  # write a new server key before opening the socket
        raise RuntimeError(f"cannot write store {store}")
    if address is None:
        try:
            sock, address = bind_udp("::", port, dual_stack=True), "::"
        except OSError:
            sock, address = bind_udp("0.0.0.0", port), "0.0.0.0"
    else:
        sock = bind_udp(address, port)
    dual_stack = sock.family == socket.AF_INET6
    transport, _ = await loop.create_datagram_endpoint(lambda: Server(matchmaker, dual_stack), sock=sock)
    for option in (socket.SO_RCVBUF, socket.SO_SNDBUF):  # room for a burst while the loop is busy
        try:
            sock.setsockopt(socket.SOL_SOCKET, option, 2 * 1024 * 1024)
        except OSError:
            pass  # the OS keeps its own size
    print(f"matchmaker: UDP {address}:{port}{' relay only' if relay_only else ''}"
          f"{' storing ' + store if store else ''} log={log_level}", flush=True)
    lock, stop, shutdown = asyncio.Lock(), asyncio.Event(), asyncio.Event()
    signals = []
    for signum in (signal.SIGTERM, signal.SIGINT):  # systemctl stop sends SIGTERM: save, then end
        try:
            loop.add_signal_handler(signum, shutdown.set)
            signals.append(signum)
        except (NotImplementedError, RuntimeError):
            pass  # Windows' loop has none; Ctrl+C still cancels asyncio.run's task
    saver = asyncio.create_task(save_loop(matchmaker, lock, stop, transport))
    try:
        while True:
            try:
                await asyncio.wait_for(shutdown.wait(), status_seconds if status_seconds > 0 else None)
                break
            except asyncio.TimeoutError:
                print(matchmaker.live_status(loop.time()), flush=True)
    finally:
        for signum in signals:
            loop.remove_signal_handler(signum)
        transport.close()
        stop.set()
        await saver  # waits out a write in flight
        async with lock:
            matchmaker.save(loop.time())  # what changed since, before the process ends


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--address", help='the address to listen on; by default "::" with IPv4 too, else 0.0.0.0')
    parser.add_argument("--port", type=int, default=47700)
    parser.add_argument("--relay-only", action="store_true",
                        help="relay every Live pair, so no player learns another's address")
    parser.add_argument("--status", type=float, default=60.0, help="seconds between status lines, 0 for none")
    parser.add_argument("--store", metavar="PATH", help="keep Live accounts, friends and stats in this JSON file")
    parser.add_argument("--log-level", choices=LOG_LEVELS, default="info",
                        help="Live event log level: none, info or debug (default info; never logs public IPs)")
    arguments = parser.parse_args()
    try:
        asyncio.run(serve(arguments.address, arguments.port, arguments.relay_only, arguments.status,
                          arguments.store, arguments.log_level))
    except RuntimeError as error:
        print(f"matchmaker: {error}", file=sys.stderr, flush=True)
        sys.exit(1)


if __name__ == "__main__":
    main()
