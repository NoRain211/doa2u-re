# SPDX-License-Identifier: GPL-3.0-or-later
import ast
import io
import re
import unittest
import zipfile
from pathlib import Path
from unittest import mock

import package_test
from package_test import PLATFORM_FILES, git, lifter_shipped, shipped


class ReleaseSelectionTest(unittest.TestCase):
    def test_windows_release_needs_the_launcher_icon(self):
        # Without it the ZIP's exes lose their icon, and updating replaces the installed ones.
        with mock.patch.object(package_test, "ICON", Path("missing.ico")), \
                mock.patch("sys.argv", ["package_test.py", "0.0-test"]):
            with self.assertRaisesRegex(SystemExit, "without their icon"):
                package_test.main()

    def test_macos_and_linux_releases_need_the_launcher_png(self):
        for platform in ("macos", "linux"):
            with self.subTest(platform), mock.patch.object(package_test, "ICON_PNG", Path("missing.png")),                     mock.patch("sys.argv", ["package_test.py", "0.0-test", "--platform", platform]):
                with self.assertRaisesRegex(SystemExit, "missing.png: the release launchers would ship without their icon"):
                    package_test.main()

    def test_platform_lists_name_tracked_files(self):
        # A renamed backend would otherwise ship to every platform.
        tracked = set(git("ls-files").decode().splitlines())
        for platform, files in PLATFORM_FILES.items():
            self.assertEqual(files - tracked, set(), platform)

    def test_shipped_tools_ship_the_tools_they_import(self):
        # import_soundtrack.py needs xbe_info.py; a dropped module fails only on a player's build.
        tools = {path for path in git("ls-files", "tools").decode().splitlines()
                 if path.endswith(".py") and path.count("/") == 1}
        for platform in PLATFORM_FILES:
            for path in sorted(p for p in tools if shipped(p, platform)):
                for node in ast.walk(ast.parse((package_test.ROOT / path).read_text(encoding="utf-8"))):
                    names = [a.name for a in node.names] if isinstance(node, ast.Import) else                         [node.module] if isinstance(node, ast.ImportFrom) and node.module and not node.level else []
                    for name in names:
                        module = f"tools/{name.split('.')[0]}.py"
                        if module in tools:
                            self.assertTrue(shipped(module, platform), f"{platform}: {path} imports {module}")

    def test_each_platform_ships_its_own_backends(self):
        self.assertTrue(shipped("recomp-runtime/d3d_presenter_d3d11.cpp", "windows"))
        self.assertFalse(shipped("recomp-runtime/d3d_presenter_d3d11.cpp", "linux"))
        self.assertFalse(shipped("recomp-runtime/overlay_d3d11.cpp", "macos"))
        # Windows builds the SDL_GPU presenter as its Vulkan renderer.
        for name in ("d3d_presenter_sdl_gpu.cpp", "d3d_presenter_inline.cpp", "d3d_shader_compiler.cpp",
                     "d3d_shader_compiler.h", "overlay_sdl_gpu.cpp"):
            self.assertTrue(shipped(f"recomp-runtime/{name}", "windows"), name)
        self.assertFalse(shipped("build_game.sh", "windows"))
        self.assertTrue(shipped("docs/building.md", "macos"))
        self.assertFalse(shipped("tools/launcher_sdl.cpp", "macos"))
        # The Linux launcher's builder stays in the repository; the Linux ZIP carries its output instead.
        self.assertFalse(shipped("tools/build_linux_launcher.sh", "linux"))
        self.assertTrue(shipped("build_steamdeck.sh", "linux"))
        self.assertFalse(shipped("build_steamdeck.sh", "windows"))
        self.assertTrue(shipped("tools/launcher-background.jpg", "windows"))
        self.assertTrue(shipped("tools/launcher-background.jpg", "macos"))
        self.assertFalse(shipped("tools/launcher-background.jpg", "linux"))
        self.assertTrue(shipped("recomp-runtime/kernel_file.c", "linux"))
        # build_game.py --disassemble reads it.
        self.assertTrue(shipped("tools/doa2u/seed_functions.json", "windows"))

    def test_prebuilt_launcher_entry_is_executable(self):
        info = package_test.executable("DOA2U-1/tools/artifacts/launcher-linux-x86_64")
        self.assertEqual((info.external_attr >> 16) & 0o777, 0o755)

    def test_every_release_ships_the_playstation_glyphs(self):
        # The game menus and every launcher draw these; a dropped PNG loses the prompts.
        names = ["LICENSE.txt"] + [f"playstation_button_color_{button}.png"
                                   for button in ("cross", "circle", "square", "triangle")] +             [f"playstation_trigger_{trigger}.png" for trigger in ("l1", "l2", "r1", "r2")]
        tracked = git("ls-files", "assets/glyphs/playstation").decode().splitlines()
        for name in names:
            path = f"assets/glyphs/playstation/{name}"
            self.assertIn(path, tracked)
            for platform in PLATFORM_FILES:
                self.assertTrue(shipped(path, platform), (path, platform))

    def test_developer_notes_stay_out(self):
        for path in ("AGENTS.md", "CONTEXT.md", "README.md", "docs/bring-up.md", "tools/test_run_game.py",
                     "tools/matchmaker_tv.py", "tools/decomp_audit.py", "tools/desync_diff.py"):
            self.assertFalse(shipped(path, "windows"), path)
        # Texture dumps are extracted game art and replacement packs are the player's.
        self.assertFalse(shipped("textures/dumps/title.png", "windows"))
        self.assertFalse(shipped("textures/replacement/title.png", "linux"))
        self.assertTrue(lifter_shipped("tools/recomp/__main__.py"))
        self.assertTrue(lifter_shipped("LICENSES/LGPL-2.1.txt"))
        self.assertTrue(lifter_shipped("templates/runtime/recomp_types.h"))
        self.assertFalse(lifter_shipped("tools/recomp/test_lifter_fpu.py"))
        self.assertFalse(lifter_shipped("README.md"))
        self.assertFalse(lifter_shipped("src/kernel/kernel.c"))

    def test_netplay_trees_match_the_runtime_build(self):
        # The runner's fallback for a checkout must hash the trees a release's NETPLAY names.
        cmake = (package_test.ROOT / "recomp-runtime/CMakeLists.txt").read_text(encoding="utf-8")
        found = re.search(r"git rev-parse((?: HEAD:\S+)+)", cmake)
        self.assertIsNotNone(found)
        self.assertEqual(tuple(arg.removeprefix("HEAD:") for arg in found.group(1).split()),
                         package_test.NETPLAY_TREES)

    def test_release_carries_version_and_netplay_trees(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as package:
            package_test.write_identity(package, "DOA2U-0.0-test", "0.0-test")
        with zipfile.ZipFile(data) as package:
            self.assertEqual(package.read("DOA2U-0.0-test/VERSION"), b"0.0-test")
            trees = package.read("DOA2U-0.0-test/NETPLAY").decode()
        expected = [git("rev-parse", f"HEAD:{tree}").decode().strip() for tree in package_test.NETPLAY_TREES]
        self.assertEqual(trees, " ".join(expected))

    def test_dotnet_file_version_parsing(self):
        self.assertEqual(package_test._file_version(None), "0.0.0.0")
        self.assertEqual(package_test._file_version("0.6.0"), "0.6.0.0")
        self.assertEqual(package_test._file_version("v0.6.1-rc2"), "0.6.1.0")
        self.assertEqual(package_test._file_version("1.2.3.4"), "1.2.3.4")
        self.assertEqual(package_test._file_version("dev"), "0.0.0.0")

    def test_build_launchers_requires_dotnet_on_path(self):
        with mock.patch("package_test.shutil.which", return_value=None):
            with self.assertRaisesRegex(SystemExit, "dotnet"):
                package_test.build_launchers(Path("unused"))


if __name__ == "__main__":
    unittest.main()
