# SPDX-License-Identifier: GPL-3.0-or-later
"""The matchmaker's --store file: one JSON document of accounts and what outlives the process.

matchmaker.py owns the state; this module turns it into a document, a document back into
state, and writes the file so a crash leaves the last good one."""
import itertools
import json
import os
import struct
import sys
import tempfile
from collections.abc import Iterator

STORE_VERSION = 1
STORE_SECONDS = 30.0  # at most this often is --store written
WALL_EPOCH = 1e9  # a wall clock time is past 2001; a store from before it held the monotonic clock
BAD_ENTRY = (KeyError, TypeError, ValueError, AttributeError, IndexError,
             OverflowError, struct.error)  # an entry raising one of these is skipped, never the whole store
ROWS_PER_WRITE = 64  # rows a write encodes at once, so no one encode holds the GIL from the event loop for long


def _domain(matchmaker):
    """The module that defines the matchmaker's class: its account types, wire formats and limits."""
    return sys.modules[type(matchmaker).__module__]


def sync_folder(folder):
    """Makes a rename in folder durable; Windows cannot open a folder, so it never can there."""
    try:
        handle = os.open(folder, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    except OSError:
        return
    try:
        os.fsync(handle)
    except OSError:
        pass
    finally:
        os.close(handle)


def _write_json(file, sections):
    """Writes sections, (key, value) pairs, as json.dump(dict(sections), sort_keys=True,
    separators=(",", ":")) would, encoding a list ROWS_PER_WRITE rows at a time."""
    encode = json.JSONEncoder(sort_keys=True, separators=(",", ":")).encode
    file.write("{")
    for index, (key, value) in enumerate(sorted(sections, key=lambda section: section[0])):
        file.write(("," if index else "") + encode(key) + ":")
        if not isinstance(value, (list, Iterator)):
            file.write(encode(value))
            continue
        rows, separator = iter(value), ""
        file.write("[")
        while batch := list(itertools.islice(rows, ROWS_PER_WRITE)):
            file.write(separator + encode(batch)[1:-1])
            separator = ","
        file.write("]")
    file.write("}\n")


def write_document(path, document):
    """Writes the store beside itself, syncs it and renames it, so a crash leaves the last good file.

    Blocks on the disk; returns whether it wrote."""
    return _write_file(path, lambda: document.items())


def write_snapshot(path, snapshot):
    """write_document for a snapshot_state: the same bytes, without the whole document in memory.

    Blocks on the disk and builds the rows as it writes them, so serve() calls it in a thread."""
    return _write_file(path, lambda: _sections(snapshot))


def _write_file(path, sections):
    folder = os.path.dirname(path) or "."
    temporary = None
    try:
        # A fresh name, created exclusively, so a leftover file or a symlink at
        # a fixed .tmp is never written through.
        handle, temporary = tempfile.mkstemp(prefix=os.path.basename(path) + ".", suffix=".tmp", dir=folder)
        with os.fdopen(handle, "w", encoding="utf-8", newline="\n") as file:
            _write_json(file, sections())
            file.flush()
            os.fsync(file.fileno())  # the data must be on the disk before the name changes
        os.replace(temporary, path)
        temporary = None
        sync_folder(folder)
    except OSError as error:
        print(f"matchmaker: cannot write {path}: {error}", file=sys.stderr, flush=True)
        return False
    finally:
        if temporary is not None:
            try:
                os.unlink(temporary)  # a failed write leaves the last good file and no temp
            except OSError:
                pass
    return True


def load_document(matchmaker, path):
    """Reads path into matchmaker and returns "missing", "loaded", or "unreadable".

    An unreadable or foreign file leaves matchmaker empty so the caller refuses to overwrite it."""
    domain = _domain(matchmaker)
    try:
        with open(path, "r", encoding="utf-8") as file:
            data = json.load(file)
    except FileNotFoundError:
        return "missing"
    except (OSError, ValueError) as error:
        print(f"matchmaker: cannot read {path}: {error}", file=sys.stderr, flush=True)
        return "unreadable"
    if not isinstance(data, dict) or data.get("version") != STORE_VERSION:
        print(f"matchmaker: {path} is not version {STORE_VERSION}", file=sys.stderr, flush=True)
        return "unreadable"
    loaded = matchmaker.clock()  # a store from before seen existed counts as seen now
    wall = matchmaker.wall()
    skipped = 0

    def entries(name):
        value = data.get(name, [])
        return value if isinstance(value, list) else []

    def heard(value):
        """The loop clock's time from a store's wall clock one; an old store held monotonic seconds."""
        try:
            when = float(value)
        except (TypeError, ValueError):  # no time at all: heard now, as an absent seen is
            return loaded  # one too large for float() raises, and its section skips the entry
        if when < WALL_EPOCH:
            return loaded
        return loaded - max(0.0, wall - when)

    def xuids(*values):
        """XUIDs as ints, refusing one an answer could not carry."""
        values = tuple(int(value) for value in values)
        for value in values:
            if not 0 <= value <= 0xffffffffffffffff:
                raise ValueError("not a XUID")
        return values

    def pair(entry):
        if len(entry) != 2:
            raise ValueError("not a pair")
        return xuids(entry[0], entry[1])

    if "server_key" in data:
        server_key = data["server_key"]
        try:
            if not isinstance(server_key, str) or len(server_key) != 64:
                raise ValueError("not a 32-byte hex key")
            seed = bytes.fromhex(server_key)
            if len(seed) != 32:
                raise ValueError("not a 32-byte hex key")
        except ValueError as error:
            print(f"matchmaker: invalid server_key in {path}: {error}", file=sys.stderr, flush=True)
            return "unreadable"
        if not matchmaker.server_key_given:
            matchmaker.set_server_key(seed)
        matchmaker.server_key_stored = seed
    for entry in entries("accounts"):
        try:
            # An Ed25519 account keeps its public key; any other, the hash of its proof.
            auth = "ed25519" if entry.get("auth") == "ed25519" else "hmac"
            raw_key = bytes.fromhex(entry["pubkey" if auth == "ed25519" else "proof"])
            if len(raw_key) != 32:
                raise ValueError("not a 32-byte key")
            if auth == "ed25519" and not domain.ed25519.valid_public_key(raw_key):
                raise ValueError("invalid Ed25519 public key")
            account = domain.Account(xuids(entry["xuid"])[0],
                                     raw_key,
                                     domain.printable(entry["gamertag"].encode("utf-8")) or b"PLAYER",
                                     int(entry["title"]), auth)
            if not 0 <= account.title <= 0xffffffff:  # a FRIEND row carries it
                raise ValueError("not a title id")
            account.seen = heard(entry.get("seen", loaded))
        except BAD_ENTRY:
            skipped += 1
            continue
        if account.xuid == 0 or account.xuid in matchmaker.accounts:
            continue
        account.ina = matchmaker.next_ina()
        matchmaker.add_account(account)
    for entry in entries("friends"):
        try:
            first, second = pair(entry)
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.add_friend(first, second)
    requests = []
    for entry in entries("requests"):
        try:
            source, target = xuids(entry[0], entry[1])
            when = heard(entry[2]) if len(entry) > 2 else loaded
        except BAD_ENTRY:
            skipped += 1
            continue
        requests.append(((source, target), when))
    # Oldest first, the order they are made in, so the oldest is the first to expire.
    for key, when in sorted(requests, key=lambda request: request[1]):
        matchmaker.requests[key] = when
    invites = []
    for entry in entries("invites"):
        try:
            invite = domain.Invite(bytes.fromhex(entry["kid"]), entry["answer"],
                            heard(entry["seen"]) if "seen" in entry else loaded)
            from_xuid, to_xuid = xuids(entry["from"], entry["to"])
        except BAD_ENTRY:
            skipped += 1
            continue
        invites.append(((from_xuid, to_xuid), invite))
    for key, invite in sorted(invites, key=lambda pair: pair[1].seen):
        matchmaker.invites[key] = invite
    for entry in entries("mutes"):
        try:
            owner, muted = pair(entry)
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.mutes.setdefault(owner, set()).add(muted)
    for entry in entries("feedback"):
        try:
            xuid = xuids(entry["xuid"])[0]
            types = {}
            for kind, senders in entry["types"]:
                kind = int(kind)
                if not 0 <= kind <= 0xffffffff:
                    raise ValueError("not a feedback type")
                if not isinstance(senders, list):
                    raise TypeError("not a sender list")  # a string would unpack into digits
                senders = sorted(set(xuids(*senders)))[:domain.MAX_FEEDBACK_COUNT]
                if senders:
                    types[kind] = set(senders)
            # The cap holds per target, so a second entry for one XUID counts too.
            if len(matchmaker.feedback_kinds.get(xuid, set()) | set(types)) > domain.MAX_FEEDBACK_KINDS:
                raise ValueError("too many feedback types")
        except BAD_ENTRY:
            skipped += 1
            continue
        for kind, senders in types.items():
            matchmaker.feedback[(xuid, kind)] = senders
            matchmaker.feedback_kinds.setdefault(xuid, set()).add(kind)
    for entry in entries("stats"):
        try:
            stats = {(int(stat_id), int(kind), int(value)) for stat_id, kind, value in entry["stats"]}
            board, xuid = int(entry["board"]), int(entry["xuid"])
            # A number the wire cannot carry would fail every read of the row: skip it here.
            for stat_id, kind, value in stats:
                if not (0 <= stat_id <= 0xffff and kind in (1, 2, 3) and -(1 << 63) <= value < (1 << 63)
                        and domain.sortable_stat((kind, value))):
                    raise ValueError("not a finite score")
            if not stats:
                continue  # an empty row from an older store would take a board for nothing
            if not (0 <= board <= 0xffffffff and 0 <= xuid <= 0xffffffffffffffff):
                raise ValueError("not a board and XUID")
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.stats[(board, xuid)] = {stat_id: (kind, value) for stat_id, kind, value in stats}
        matchmaker.stats_by_board.setdefault(board, set()).add(xuid)
        matchmaker.boards_of.setdefault(xuid, set()).add(board)
    if skipped:
        print(f"matchmaker: skipped {skipped} malformed entries in {path}", file=sys.stderr, flush=True)
    return "loaded"


def snapshot_state(matchmaker, now):
    """The stored state as tuples of immutable values: cheap enough to take on the event loop, and
    safe for write_snapshot to read in a thread while the loop goes on changing matchmaker."""
    return {
        "now": matchmaker.clock() if now is None else now,
        "wall": matchmaker.wall(),
        "accounts": [(account.xuid, account.key, account.gamertag, account.title, account.seen, account.auth)
                     for account in matchmaker.accounts.values()],
        "server_key": matchmaker.server_seed,
        "feedback": [(key, tuple(senders)) for key, senders in matchmaker.feedback.items()],
        "friends": [(first, tuple(others)) for first, others in matchmaker.friends.items()],
        "requests": list(matchmaker.requests.items()),
        "invites": [(key, invite.kid, invite.answer, invite.seen) for key, invite in matchmaker.invites.items()],
        "mutes": [(owner, tuple(mutes)) for owner, mutes in matchmaker.mutes.items()],
        "stats": [(key, stats.copy()) for key, stats in matchmaker.stats.items()],
    }


def _sections(snapshot):
    """The document's (key, value) pairs for a snapshot, its rows made as they are read,
    with loop-clock times as wall-clock ones."""
    now, wall = snapshot["now"], snapshot["wall"]

    def heard(seen):
        """The wall clock's time for a time the loop clock gave."""
        return wall - max(0.0, now - seen)

    def feedback_rows():
        """Senders per target and type; MAX_FEEDBACK_KINDS bounds each target's list."""
        by_target = {}
        for (xuid, kind), senders in snapshot["feedback"]:
            by_target.setdefault(xuid, []).append([kind, sorted(senders)])
        return ({"xuid": xuid, "types": sorted(types)} for xuid, types in sorted(by_target.items()))

    def account_row(xuid, key, gamertag, title, seen, auth):
        # "proof" is the name earlier stores gave this hash of the proof, so they still load.
        row = {"xuid": xuid, "gamertag": gamertag.decode("ascii", "replace"), "title": title, "seen": heard(seen)}
        if auth == "ed25519":
            row.update(auth=auth, pubkey=key.hex())
        else:
            row["proof"] = key.hex()
        return row

    return [
        ("accounts", (account_row(*account) for account in snapshot["accounts"])),
        ("feedback", feedback_rows()),
        ("friends", sorted([first, second] for first, others in snapshot["friends"] for second in others
                           if first < second)),
        ("invites", ({"kid": kid.hex(), "from": source, "to": target, "answer": answer, "seen": heard(seen)}
                     for (source, target), kid, answer, seen in sorted(snapshot["invites"]))),
        ("mutes", sorted([owner, muted] for owner, mutes in snapshot["mutes"] for muted in mutes)),
        ("requests", sorted([source, target, heard(when)] for (source, target), when in snapshot["requests"])),
        ("server_key", snapshot["server_key"].hex()),  # the seed ED_NONCE answers are signed with
        ("stats", ({"board": board, "xuid": xuid,
                    "stats": [[stat_id, kind, value] for stat_id, (kind, value) in sorted(stats.items())]}
                   for (board, xuid), stats in sorted(snapshot["stats"]))),
        ("version", STORE_VERSION),
    ]


def build_document(matchmaker, now):
    """The JSON-ready snapshot of matchmaker's stored state, with loop-clock times as wall-clock ones."""
    return {key: list(value) if isinstance(value, Iterator) else value
            for key, value in _sections(snapshot_state(matchmaker, now))}
