#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare both players' desync dumps from one match (private/play-logs/desync-*.bin).

    python tools/desync_diff.py mine.bin theirs.bin

Each runner writes its dump when a Live session's desync check fails, or when the
other runner's session failed (recomp-runtime/netplay_desync_dump.cpp).
For each check frame both dumps hold, this prints which kept span differs and the
exact guest address runs that differ.
"""
from pathlib import Path
import struct
import sys

# RecompDesyncLog::writeDump's format v1: magic, version, reason, player, current frame, compared frame,
# local hash, peer frame, peer hash, rollbacks, build digest, kept count, own count, record count.
HEADER = struct.Struct("<4sIIIIIQIQI64sIII")
REASONS = ("desync", "timeout", "rewind", "peer left", "peer ended", "save")
MAX_RUNS = 64  # per span and frame; a wholly different span would otherwise print thousands
SHOWN_BYTES = 16


def load(path):
    """A dump as a dict; the records map each check frame to (combined hash, span hashes, raw bytes)."""
    data = Path(path).read_bytes()
    if len(data) < HEADER.size:
        raise ValueError(f"{path}: too short for a desync dump")
    (magic, version, reason, player, current, compared, local, peer_frame, peer_hash, rollbacks,
     digest, kept_count, own_count, record_count) = HEADER.unpack_from(data)
    if magic != b"D2DS" or version != 1:
        raise ValueError(f"{path}: not a version 1 desync dump")
    at = HEADER.size
    spans = struct.unpack_from(f"<{2 * (kept_count + own_count)}I", data, at)
    at += 8 * (kept_count + own_count)
    kept = list(zip(spans[0:2 * kept_count:2], spans[1:2 * kept_count:2]))
    own = list(zip(spans[2 * kept_count::2], spans[2 * kept_count + 1::2]))
    if any(stop < start for start, stop in kept + own):
        raise ValueError(f"{path}: invalid span range (stop < start)")
    total = sum(stop - start for start, stop in kept)
    records = {}
    for _ in range(record_count):
        frame, combined, span_count = struct.unpack_from("<IQI", data, at)
        at += 16
        span_hashes = struct.unpack_from(f"<{span_count}Q", data, at)
        at += 8 * span_count
        raw = data[at:at + total]
        if len(raw) != total:
            raise ValueError(f"{path}: truncated at frame {frame}")
        at += total
        records[frame] = (combined, span_hashes, raw)
    if at != len(data):
        raise ValueError(f"{path}: {len(data) - at} bytes after the last record")
    return {"reason": reason, "player": player, "current": current, "compared": compared, "local": local,
            "peer_frame": peer_frame, "peer_hash": peer_hash, "rollbacks": rollbacks,
            "digest": digest.rstrip(b"\0").decode("ascii", "replace"), "kept": kept, "own": own,
            "records": records}


def runs(a, b, base):
    """(guest address, length, offset) of each run where the equal-length byte strings a and b differ."""
    found, start = [], None
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y and start is None:
            start = i
        elif x == y and start is not None:
            found.append((base + start, i - start, start))
            start = None
    if start is not None:
        found.append((base + start, len(a) - start, start))
    return found


def diff(mine, theirs, out=print):
    """Prints the shared check frames' differences; returns how many frames differ, or None with none shared."""
    if mine["digest"] != theirs["digest"]:
        raise ValueError(f"different builds: {mine['digest'] or '(none)'} and {theirs['digest'] or '(none)'}")
    if mine["kept"] != theirs["kept"] or mine["own"] != theirs["own"]:
        raise ValueError("different span tables: the builds hash different guest RAM")
    for name, dump in (("mine", mine), ("theirs", theirs)):
        reason = REASONS[dump["reason"]] if dump["reason"] < len(REASONS) else str(dump["reason"])
        out(f"{name}: player {dump['player']}, {reason} at frame {dump['current']}, compared frame "
            f"{dump['compared']}, {dump['rollbacks']} rewinds, frames {sorted(dump['records'])}")
    shared = sorted(set(mine["records"]) & set(theirs["records"]))
    if not shared:
        out("no check frame is in both dumps")
        return None
    differing = 0
    for frame in shared:
        combined, _, raw = mine["records"][frame]
        their_combined, _, their_raw = theirs["records"][frame]
        out(f"frame {frame}: {'same' if raw == their_raw else 'differs'} "
            f"(hash {combined:016x} mine, {their_combined:016x} theirs)")
        differing += raw != their_raw
        at = 0
        for index, (start, stop) in enumerate(mine["kept"]):
            a, b = raw[at:at + stop - start], their_raw[at:at + stop - start]
            at += stop - start
            if a == b:
                out(f"  span {index} {start:#x}-{stop:#x}: same")
                continue
            found = runs(a, b, start)
            out(f"  span {index} {start:#x}-{stop:#x}: {len(found)} differing runs")
            for address, length, offset in found[:MAX_RUNS]:
                shown = min(length, SHOWN_BYTES)
                out(f"    {address:#010x} - {address + length - 1:#010x}, {length} bytes: "
                    f"{a[offset:offset + shown].hex(' ')} mine, {b[offset:offset + shown].hex(' ')} theirs")
            if len(found) > MAX_RUNS:
                out(f"    ... {len(found) - MAX_RUNS} more runs")
    return differing


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 2:
        raise SystemExit(__doc__)
    try:
        differing = diff(load(argv[0]), load(argv[1]))
    except (OSError, ValueError, struct.error) as error:
        raise SystemExit(f"desync_diff: {error}")
    return 1 if differing is None else 0


if __name__ == "__main__":
    sys.exit(main())
