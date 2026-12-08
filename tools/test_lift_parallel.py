# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for --manual-functions support in tools/lift_parallel.py."""
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

import decomp_audit
import lift_parallel


class LiftParallelManualTests(unittest.TestCase):
    def test_load_manual_functions_accepts_list_objects_and_pinned_map(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            bare = root / "bare.json"
            bare.write_text(json.dumps(["0x00283EA0", 0x00283FC0]), encoding="utf-8")
            addrs, pinned = lift_parallel.load_manual_functions(bare)
            self.assertEqual(addrs, {0x00283EA0, 0x00283FC0})
            self.assertEqual(pinned, {})

            objs = root / "objs.json"
            objs.write_text(
                json.dumps([{"start": "0x00284260"}, {"address": "0x002842C0"}]),
                encoding="utf-8",
            )
            addrs, pinned = lift_parallel.load_manual_functions(objs)
            self.assertEqual(addrs, {0x00284260, 0x002842C0})
            self.assertEqual(pinned, {})

            mapping = root / "map.json"
            mapping.write_text(
                json.dumps({"0x00286790": "sphere_in_view_cone", "0x00286C00": ""}),
                encoding="utf-8",
            )
            addrs, pinned = lift_parallel.load_manual_functions(mapping)
            self.assertEqual(addrs, {0x00286790, 0x00286C00})
            self.assertEqual(pinned, {0x00286790: "sphere_in_view_cone"})

            self.assertEqual(lift_parallel.load_manual_functions(None), (set(), {}))

    def test_translate_slice_skips_manual_functions_and_forwards_set(self):
        translated_calls = []

        class FakeLifter:
            def __init__(self):
                self.manual_functions = set()
                self.referenced_calls = {}
                self.unimplemented = {}

        class FakeFT:
            def __init__(self):
                self.lifter = FakeLifter()
                self.owned_function_starts = set()
                self._recovered_cfg = {}
                self.coalesced_function_starts = set()
                self._flag_tag_functions = set()

            def translate_function(self, addr, info):
                translated_calls.append((addr, set(self.lifter.manual_functions)))
                return f"void {info['name']}(void) {{}}"

        old_ft = lift_parallel._WORKER_FT
        old_funcs = lift_parallel._WORKER_FUNCS
        try:
            lift_parallel._WORKER_FT = FakeFT()
            lift_parallel._WORKER_FUNCS = {
                0x00020000: {"name": "sub_00020000"},
                0x00020100: {"name": "sub_00020100"},
            }
            payload = (
                [0x00020000, 0x00020100],
                {},
                set(),
                {},
                set(),
                set(),
                None,
                frozenset(),
                None,
                None,
                None,
                frozenset({0x00020100}),
            )
            translated, _, _ = lift_parallel._translate_slice(payload)
        finally:
            lift_parallel._WORKER_FT = old_ft
            lift_parallel._WORKER_FUNCS = old_funcs

        self.assertEqual(list(translated.keys()), [0x00020000])
        self.assertEqual(translated_calls, [(0x00020000, {0x00020100})])

    def test_decomp_audit_export_roundtrips_into_lift_parallel(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "manual.json"
            rc = decomp_audit.main(
                ["--export-manual", str(out), "--groups", "render_state,render_draw"]
            )
            self.assertEqual(rc, 0)
            addrs, pinned = lift_parallel.load_manual_functions(out)
        self.assertEqual(
            addrs,
            {
                0x00286790,
                0x00286C00,
                0x00286D30,
                0x00287000,
                0x00288A00,
                0x00288AA0,
                0x00288E40,
            },
        )
        self.assertEqual(pinned, {})


if __name__ == "__main__":
    unittest.main()
