# SPDX-License-Identifier: GPL-3.0-or-later
"""The matchmaker's --store file: one JSON document of accounts and what outlives the process.

matchmaker.py owns the state; this module turns it into a document, a document back into
state, and writes the file so a crash leaves the last good one."""
import json
import os
import struct
import sys
import tempfile

STORE_VERSION = 1
STORE_SECONDS = 30.0  # at most this often is --store written
WALL_EPOCH = 1e9  # a wall clock time is past 2001; a store from before it held the monotonic clock
BAD_ENTRY = (KeyError, TypeError, ValueError, AttributeError, IndexError,
             OverflowError, struct.error)  # an entry raising one of these is skipped, never the whole store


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


def write_document(path, document):
    """Writes the store beside itself, syncs it and renames it, so a crash leaves the last good file.

    Blocks on the disk; returns whether it wrote."""
    folder = os.path.dirname(path) or "."
    temporary = None
    try:
        # A fresh name, created exclusively, so a leftover file or a symlink at
        # a fixed .tmp is never written through.
        handle, temporary = tempfile.mkstemp(prefix=os.path.basename(path) + ".", suffix=".tmp", dir=folder)
        with os.fdopen(handle, "w", encoding="utf-8", newline="\n") as file:
            json.dump(document, file, sort_keys=True, separators=(",", ":"))
            file.write("\n")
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
    """Reads path into matchmaker; a missing, unreadable or foreign file leaves it empty."""
    domain = _domain(matchmaker)
    try:
        with open(path, "r", encoding="utf-8") as file:
            data = json.load(file)
    except FileNotFoundError:
        return
    except (OSError, ValueError) as error:
        print(f"matchmaker: cannot read {path}: {error}", file=sys.stderr, flush=True)
        return
    if not isinstance(data, dict) or data.get("version") != STORE_VERSION:
        print(f"matchmaker: {path} is not version {STORE_VERSION}", file=sys.stderr, flush=True)
        return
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
        """XUIDs as ints, refusing one an answer could not carry (struct.error, a BAD_ENTRY)."""
        values = tuple(int(value) for value in values)
        struct.pack(f">{len(values)}Q", *values)
        return values

    def pair(entry):
        if len(entry) != 2:
            raise ValueError("not a pair")
        return xuids(entry[0], entry[1])

    for entry in entries("accounts"):
        try:
            account = domain.Account(xuids(entry["xuid"])[0], bytes.fromhex(entry["proof"])[:32],
                                     domain.printable(entry["gamertag"].encode("utf-8")) or b"PLAYER",
                                     int(entry["title"]))
            struct.pack(">I", account.title)  # a FRIEND row carries it
            account.seen = heard(entry.get("seen", loaded))
        except BAD_ENTRY:
            skipped += 1
            continue
        if account.xuid == 0 or account.xuid in matchmaker.accounts or len(account.key) != 32:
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
    for entry in entries("requests"):
        try:
            source, target = xuids(entry[0], entry[1])
            when = heard(entry[2]) if len(entry) > 2 else loaded
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.requests[(source, target)] = when
    for entry in entries("invites"):
        try:
            invite = domain.Invite(bytes.fromhex(entry["kid"]), entry["answer"],
                            heard(entry["seen"]) if "seen" in entry else loaded)
            from_xuid, to_xuid = xuids(entry["from"], entry["to"])
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.invites[(from_xuid, to_xuid)] = invite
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
            for item in stats:
                domain.STAT_ITEM.pack(*item)
                if item[1] not in (1, 2, 3) or not domain.sortable_stat(item[1:]):
                    raise ValueError("not a finite score")
            if not stats:
                continue  # an empty row from an older store would take a board for nothing
            domain.STAT_WRITE_BODY.pack(0, board, xuid, 0)
        except BAD_ENTRY:
            skipped += 1
            continue
        matchmaker.stats[(board, xuid)] = {stat_id: (kind, value) for stat_id, kind, value in stats}
        matchmaker.stats_by_board.setdefault(board, set()).add(xuid)
        matchmaker.boards_of.setdefault(xuid, set()).add(board)
    if skipped:
        print(f"matchmaker: skipped {skipped} malformed entries in {path}", file=sys.stderr, flush=True)


def build_document(matchmaker, now):
    """The JSON-ready snapshot of matchmaker's stored state, with loop-clock times as wall-clock ones."""
    now = matchmaker.clock() if now is None else now
    wall = matchmaker.wall()

    def heard(seen):
        """The wall clock's time for a time the loop clock gave."""
        return wall - max(0.0, now - seen)

    def feedback_rows():
        """Senders per target and type; MAX_FEEDBACK_KINDS bounds each target's list."""
        by_target = {}
        for (xuid, kind), senders in matchmaker.feedback.items():
            by_target.setdefault(xuid, []).append([kind, sorted(senders)])
        return [{"xuid": xuid, "types": sorted(types)} for xuid, types in sorted(by_target.items())]

    return {
        "version": STORE_VERSION,
        # "proof" is the name earlier stores gave this hash of the proof, so they still load.
        "accounts": [{"xuid": account.xuid, "proof": account.key.hex(),
                      "gamertag": account.gamertag.decode("ascii", "replace"), "title": account.title,
                      "seen": heard(account.seen)}
                     for account in matchmaker.accounts.values()],
        "feedback": feedback_rows(),
        "friends": sorted([first, second] for first, others in matchmaker.friends.items() for second in others
                          if first < second),
        "requests": sorted([source, target, heard(when)] for (source, target), when in matchmaker.requests.items()),
        "invites": [{"kid": invite.kid.hex(), "from": source, "to": target, "answer": invite.answer,
                     "seen": heard(invite.seen)}
                    for (source, target), invite in sorted(matchmaker.invites.items())],
        "mutes": sorted([owner, muted] for owner, mutes in matchmaker.mutes.items() for muted in mutes),
        "stats": [{"board": board, "xuid": xuid,
                   "stats": [[stat_id, kind, value] for stat_id, (kind, value) in sorted(stats.items())]}
                  for (board, xuid), stats in sorted(matchmaker.stats.items())],
    }
