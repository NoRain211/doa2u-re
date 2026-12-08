# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/desync_diff.py on synthetic dumps in writeDesyncSpans' format v1."""
import os
import struct
import tempfile
import unittest

import desync_diff

KEPT = [(0x1000, 0x1010), (0x2000, 0x2008)]
OWN = [(0x1004, 0x1008)]


def dump(records, digest=b"ab" * 32, player=0, kept=KEPT, own=OWN):
    """A dump's bytes; records maps a check frame to its raw kept bytes."""
    data = desync_diff.HEADER.pack(b"D2DS", 1, 0, player, 31, 30, 7, 30, 8, 2, digest,
                                   len(kept), len(own), len(records))
    for start, stop in kept + own:
        data += struct.pack("<II", start, stop)
    for frame, raw in records.items():
        data += struct.pack("<IQI", frame, frame * 3, len(kept)) + struct.pack(f"<{len(kept)}Q", *range(len(kept)))
        data += raw
    return data


class DesyncDiffTest(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)

    def write(self, name, data):
        path = os.path.join(self.folder.name, name)
        with open(path, "wb") as out:
            out.write(data)
        return path

    def compare(self, mine, theirs):
        lines = []
        result = desync_diff.diff(desync_diff.load(self.write("a.bin", mine)),
                                  desync_diff.load(self.write("b.bin", theirs)), lines.append)
        return result, lines

    def test_names_the_differing_addresses(self):
        same = bytes(range(24))
        changed = bytearray(same)
        changed[1:3] = b"\xff\xfe"  # 0x1001-0x1002 in span 0
        changed[23] = 0xaa  # 0x2007 in span 1
        result, lines = self.compare(dump({1: same, 30: same}), dump({30: bytes(changed), 60: same}, player=1))
        self.assertEqual(result, 1)
        self.assertIn("frame 30: differs (hash 000000000000005a mine, 000000000000005a theirs)", lines)
        self.assertIn("  span 0 0x1000-0x1010: 1 differing runs", lines)
        self.assertIn("    0x00001001 - 0x00001002, 2 bytes: 01 02 mine, ff fe theirs", lines)
        self.assertIn("    0x00002007 - 0x00002007, 1 bytes: 17 mine, aa theirs", lines)
        # Frames 1 and 60 are in one dump each.
        self.assertFalse(any(line.startswith(("frame 1:", "frame 60:")) for line in lines))

    def test_identical_frames_and_no_shared_frame(self):
        raw = bytes(24)
        result, lines = self.compare(dump({30: raw}), dump({30: raw}))
        self.assertEqual(result, 0)
        self.assertIn("  span 1 0x2000-0x2008: same", lines)
        result, lines = self.compare(dump({1: raw}), dump({30: raw}))
        self.assertIsNone(result)
        self.assertIn("no check frame is in both dumps", lines)

    def test_refuses_mismatched_builds_and_spans(self):
        raw = bytes(24)
        with self.assertRaisesRegex(ValueError, "different builds"):
            self.compare(dump({30: raw}), dump({30: raw}, digest=b"cd" * 32))
        with self.assertRaisesRegex(ValueError, "different span tables"):
            self.compare(dump({30: raw}), dump({30: raw}, own=[]))

    def test_refuses_damaged_dumps(self):
        with self.assertRaisesRegex(ValueError, "not a version 1"):
            desync_diff.load(self.write("bad.bin", b"XXXX" + dump({30: bytes(24)})[4:]))
        with self.assertRaisesRegex(ValueError, "truncated"):
            desync_diff.load(self.write("short.bin", dump({30: bytes(24)})[:-1]))
        with self.assertRaisesRegex(ValueError, "invalid span range"):
            desync_diff.load(self.write("inverted.bin", dump({}, kept=[(0x2000, 0x1000)])))
        self.assertEqual(desync_diff.main([self.write("a.bin", dump({1: bytes(24)})),
                                           self.write("b.bin", dump({30: bytes(24)}))]), 1)
        self.assertEqual(desync_diff.main([self.write("same1.bin", dump({30: bytes(24)})),
                                           self.write("same2.bin", dump({30: bytes(24)}))]), 0)
        self.assertEqual(desync_diff.main([self.write("diff1.bin", dump({30: bytes(24)})),
                                           self.write("diff2.bin", dump({30: b"\x01" + bytes(23)}))]), 1)
        with self.assertRaisesRegex(SystemExit, "desync_diff: .*too short"):
            desync_diff.main([self.write("empty.bin", b""), self.write("b.bin", dump({}))])


if __name__ == "__main__":
    unittest.main()
