# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/decomp_audit.py."""
import json
import tempfile
import unittest
from pathlib import Path

import decomp_audit


def _write_fixture(root, *, include_test=True, duplicate=False, readme_stale=False, reg_bound=True):
    (root / "tools/doa2u/functions").mkdir(parents=True)
    (root / "recomp-runtime").mkdir(parents=True)

    (root / "tools/doa2u/functions/00.json").write_text(
        json.dumps([
            {"start": "0x00020000", "size": 100, "section": ".text", "name": "sub_00020000"},
            {"start": "0x00020100", "size": 200, "section": ".text", "name": "sub_00020100"},
            {"start": "0x002C0000", "size": 300, "section": ".text", "name": "sub_002C0000"},
            {"start": "0x00360000", "size": 400, "section": "D3D", "name": "sub_00360000"},
        ]),
        encoding="utf-8",
    )

    registry = [
        {
            "start": "0x00020000",
            "name": "sample_func",
            "tag": "GAME",
            "status": "bound" if reg_bound else "decompiled",
            **(
                {"source": "recomp-runtime/game_alpha.c", "symbol": "sample_func"}
                if reg_bound
                else {}
            ),
        },
        {"start": "0x00020100", "name": "other_func", "tag": "GAME"},
    ]
    (root / "tools/doa2u/function_status.json").write_text(
        json.dumps(registry), encoding="utf-8"
    )

    groups_entries = '{"alpha", recomp_alpha_lookup_manual},'
    if duplicate:
        groups_entries += '\n    {"beta", recomp_beta_lookup_manual},'

    (root / "recomp-runtime/game_decomp.c").write_text(
        "static const struct { const char *name; RecompFunction (*lookup)(uint32_t); } groups[] = {\n"
        f"    {groups_entries}\n"
        "};\n",
        encoding="utf-8",
    )
    (root / "recomp-runtime/game_alpha.c").write_text(
        "static void sample_func(void) {}\n"
        "RecompFunction recomp_alpha_lookup_manual(uint32_t address) {\n"
        "    switch (address) {\n"
        "    case 0x00020000u: return sample_func;\n"
        "    default: return NULL;\n"
        "    }\n"
        "}\n",
        encoding="utf-8",
    )
    if duplicate:
        (root / "recomp-runtime/game_beta.c").write_text(
            "static void dup_func(void) {}\n"
            "RecompFunction recomp_beta_lookup_manual(uint32_t address) {\n"
            "    if (address == 0x00020000u) return dup_func;\n"
            "    return NULL;\n"
            "}\n",
            encoding="utf-8",
        )

    cmake = (
        "add_executable(recomp_alpha_test game_decomp.c game_alpha.c game_alpha_test.c)\n"
        "add_test(NAME recomp-alpha COMMAND recomp_alpha_test)\n"
        if include_test
        else "add_executable(recomp_runner game_decomp.c game_alpha.c)\n"
    )
    (root / "recomp-runtime/CMakeLists.txt").write_text(cmake, encoding="utf-8")

    table = "stale" if readme_stale else decomp_audit.expected_readme_table(registry)
    (root / "README.md").write_text(
        f"Intro\n{decomp_audit.GRID_START}\n{table}\n{decomp_audit.GRID_END}\n",
        encoding="utf-8",
    )


class DecompAuditTests(unittest.TestCase):
    def test_clean_fixture_reports_regions_and_zero_issues(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write_fixture(root)
            report = decomp_audit.audit(root)

        self.assertEqual(report["totals"]["funcs"], 4)
        self.assertEqual(report["totals"]["bytes"], 1000)
        self.assertEqual(report["totals"]["bound_funcs"], 1)
        self.assertEqual(report["totals"]["bound_bytes"], 100)
        self.assertEqual(report["regions"]["game_text"]["funcs"], 2)
        self.assertEqual(report["regions"]["game_text"]["bytes"], 300)
        self.assertEqual(report["regions"]["game_text"]["bound_funcs"], 1)
        self.assertEqual(report["regions"]["lib_text"]["funcs"], 1)
        self.assertEqual(report["regions"]["sdk"]["funcs"], 1)
        self.assertEqual(report["issues"]["duplicates"], [])
        self.assertEqual(report["issues"]["unknown_bound"], [])
        self.assertEqual(report["issues"]["untested_groups"], [])
        self.assertFalse(report["issues"]["readme_out_of_sync"])
        self.assertEqual(report["issues"]["unregistered_bound"], [])

    def test_detects_untested_group_duplicates_readme_and_registry_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write_fixture(
                root,
                include_test=False,
                duplicate=True,
                readme_stale=True,
                reg_bound=False,
            )
            report = decomp_audit.audit(root)

        self.assertEqual(len(report["issues"]["duplicates"]), 1)
        self.assertEqual(report["issues"]["duplicates"][0]["address"], "0x00020000")
        self.assertEqual(report["issues"]["untested_groups"], ["alpha", "beta"])
        self.assertTrue(report["issues"]["readme_out_of_sync"])
        self.assertEqual(len(report["issues"]["unregistered_bound"]), 2)

    def test_real_repo_has_no_duplicate_or_unknown_bindings(self):
        report = decomp_audit.audit(decomp_audit.ROOT)
        self.assertEqual(report["issues"]["duplicates"], [])
        self.assertEqual(report["issues"]["unknown_bound"], [])
        self.assertEqual(report["issues"]["untested_groups"], [])
        self.assertFalse(report["issues"]["readme_out_of_sync"])

    def test_export_rejects_empty_group_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write_fixture(root)
            self.assertTrue(decomp_audit.export_manual_functions(root, None))
            with self.assertRaises(ValueError):
                decomp_audit.export_manual_functions(root, [])


if __name__ == "__main__":
    unittest.main()
