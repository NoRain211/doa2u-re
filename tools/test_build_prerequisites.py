# SPDX-License-Identifier: GPL-3.0-or-later
"""Compiler download checks without network access."""
# Adapted from committed DOAXBV tools/test_build_prerequisites.py at 5761e89.
import hashlib
import io
import os
from pathlib import Path
import ssl
import tempfile
import unittest
from unittest import mock
import urllib.error
import zipfile

import build_prerequisites as prerequisites


class PrerequisiteTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.download = self.enterContext(mock.patch.object(
            prerequisites.urllib.request, "urlopen", side_effect=AssertionError("Unexpected download")))
        self.enterContext(mock.patch("builtins.print"))
        # Absolute, as find_on_path only searches absolute PATH entries.
        self.system_tools = str(self.root / "system-tools")
        self.enterContext(mock.patch.dict(os.environ, PATH=self.system_tools))

    def llvm_mingw_zip(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            archive.writestr("llvm-mingw-test-ucrt-x86_64/bin/clang.exe", b"clang")
        return data.getvalue()

    def test_download_installs_verified_toolchain_once_and_leads_path(self):
        payload = self.llvm_mingw_zip()
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(payload)
        with mock.patch.object(prerequisites, "LLVM_MINGW_SHA256", hashlib.sha256(payload).hexdigest()):
            clang = prerequisites.llvm_mingw(self.root)
            self.assertEqual(prerequisites.llvm_mingw(self.root), clang)
        self.assertEqual(clang.read_bytes(), b"clang")
        self.assertEqual(list((self.root / "private").iterdir()), [])
        self.download.assert_called_once_with(prerequisites.LLVM_MINGW_URL, timeout=60)
        self.assertEqual(os.environ["PATH"], os.pathsep.join([str(clang.parent), self.system_tools]))

    def test_path_toolchain_with_make_is_used_without_download(self):
        bin_dir = self.root / "winget/bin"
        bin_dir.mkdir(parents=True)
        (bin_dir / "clang.exe").write_bytes(b"clang")
        self.enterContext(mock.patch.object(prerequisites.sys, "platform", "win32"))
        self.enterContext(mock.patch.object(prerequisites.shutil, "which", return_value=str(bin_dir / "clang.exe")))
        # Plain LLVM without mingw32-make is not llvm-mingw, so it falls through to the pinned download.
        self.download.side_effect = urllib.error.URLError("offline")
        with self.assertRaisesRegex(ValueError, "Could not download"):
            prerequisites.llvm_mingw(self.root)
        (bin_dir / "mingw32-make.exe").write_bytes(b"make")
        self.assertEqual(prerequisites.llvm_mingw(self.root), bin_dir / "clang.exe")
        self.assertEqual(os.environ["PATH"].split(os.pathsep)[0], str(bin_dir))

    def test_failed_download_or_hash_installs_nothing(self):
        payload = self.llvm_mingw_zip()
        for failure, message in ((urllib.error.URLError("offline"), "Could not download"),
                                 (urllib.error.URLError(ssl.SSLCertVerificationError()), "HTTPS scanning.*clang.exe"),
                                 (None, "SHA-256")):
            with self.subTest(message=message):
                self.download.side_effect = failure or (lambda *args, **kwargs: io.BytesIO(payload))
                with self.assertRaisesRegex(ValueError, message):
                    prerequisites.llvm_mingw(self.root)
                self.assertFalse((self.root / "tools/llvm-mingw").exists())
                self.assertEqual(list((self.root / "private").iterdir()), [])

    def extract_xiso_zip(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            archive.writestr("LICENSE.TXT", b"license")
            archive.writestr("extract-xiso", b"tool")
        return data.getvalue()

    def test_extract_xiso_is_fetched_once_on_linux_without_one_on_path(self):
        payload = self.extract_xiso_zip()
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(payload)
        with mock.patch.object(prerequisites, "runs_upstream_linux_binary", return_value=True), \
                mock.patch.object(prerequisites.shutil, "which", return_value=None), \
                mock.patch.object(prerequisites, "EXTRACT_XISO_SHA256", hashlib.sha256(payload).hexdigest()):
            tool = prerequisites.extract_xiso(self.root)
            self.assertEqual(prerequisites.extract_xiso(self.root), tool)
            self.assertEqual(tool, self.root / f"private/extract-xiso-{prerequisites.EXTRACT_XISO_SHA256[:12]}")
        self.assertEqual(tool.read_bytes(), b"tool")
        self.assertEqual([p.name for p in (self.root / "private").iterdir()], [tool.name])
        self.download.assert_called_once_with(prerequisites.EXTRACT_XISO_URL, timeout=60)

    def test_extract_xiso_defers_to_path_and_other_hosts(self):
        for on_linux, on_path in ((True, "/usr/bin/extract-xiso"), (False, None)):
            with self.subTest(on_linux=on_linux), \
                    mock.patch.object(prerequisites, "runs_upstream_linux_binary", return_value=on_linux), \
                    mock.patch.object(prerequisites.shutil, "which", return_value=on_path):
                self.assertEqual(prerequisites.extract_xiso(self.root), "extract-xiso")
        self.assertFalse((self.root / "private").exists())

    def test_upstream_binary_needs_x86_64_glibc_2_34(self):
        for machine, libc, expected in (("x86_64", ("glibc", "2.39"), True), ("x86_64", ("glibc", "2.31"), False),
                                        ("x86_64", ("", ""), False), ("aarch64", ("glibc", "2.39"), False)):
            with self.subTest(machine=machine, libc=libc), \
                    mock.patch.object(prerequisites.sys, "platform", "linux"), \
                    mock.patch.object(prerequisites.platform, "machine", return_value=machine), \
                    mock.patch.object(prerequisites.platform, "libc_ver", return_value=libc):
                self.assertEqual(prerequisites.runs_upstream_linux_binary(), expected)

    def test_extract_xiso_hash_mismatch_installs_nothing(self):
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(self.extract_xiso_zip())
        with mock.patch.object(prerequisites, "runs_upstream_linux_binary", return_value=True), \
                mock.patch.object(prerequisites.shutil, "which", return_value=None):
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                prerequisites.extract_xiso(self.root)
        self.assertEqual(list((self.root / "private").iterdir()), [])

    def ffmpeg_zip(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            archive.writestr("ffmpeg-test/bin/ffmpeg.exe", b"ffmpeg")
            archive.writestr("ffmpeg-test/LICENSE", b"license")
        return data.getvalue()

    def test_ffmpeg_is_never_the_bare_name_that_a_working_directory_could_supply(self):
        with mock.patch.object(prerequisites.sys, "platform", "linux"), \
                mock.patch.object(prerequisites.shutil, "which", return_value=None):
            self.assertIsNone(prerequisites.find_ffmpeg(self.root))
            with self.assertRaisesRegex(FileNotFoundError, "tools/ffmpeg.*PATH"):
                prerequisites.ffmpeg(self.root)

    def test_ffmpeg_from_the_working_directory_is_refused(self):
        # shutil.which prepends the working directory on Windows unless NoDefaultCurrentDirectoryInExePath
        # is set, so a planted ffmpeg.exe there must not be returned.
        planted = os.path.join(os.getcwd(), "ffmpeg.exe")
        for found in (planted, os.path.join(os.curdir, "ffmpeg.exe")):
            with self.subTest(found=found), \
                    mock.patch.object(prerequisites.shutil, "which", return_value=found):
                self.assertIsNone(prerequisites.find_ffmpeg(self.root))

    def test_ffmpeg_searches_only_absolute_path_entries(self):
        elsewhere = tempfile.gettempdir()
        for entries, expected in ((("system-tools", os.curdir), ""), (("system-tools", elsewhere), elsewhere)):
            with self.subTest(entries=entries), \
                    mock.patch.dict(os.environ, PATH=os.pathsep.join(entries)), \
                    mock.patch.object(prerequisites.shutil, "which", return_value=None) as which:
                prerequisites.find_ffmpeg(self.root)
            which.assert_called_once_with("ffmpeg", path=expected)

    def test_bundled_ffmpeg_comes_before_path(self):
        bundled = self.root / prerequisites.FFMPEG / "ffmpeg.exe"
        bundled.parent.mkdir(parents=True)
        bundled.write_bytes(b"ffmpeg")
        with mock.patch.object(prerequisites.shutil, "which") as which:
            self.assertEqual(prerequisites.find_ffmpeg(self.root), str(bundled))
        which.assert_not_called()

    def test_ffmpeg_partial_folder_is_reported_before_download(self):
        (self.root / prerequisites.FFMPEG).mkdir(parents=True)
        with mock.patch.object(prerequisites.sys, "platform", "win32"):
            with self.assertRaisesRegex(ValueError, "exists but has no ffmpeg.exe"):
                prerequisites.ffmpeg(self.root)
        self.download.assert_not_called()

    def test_ffmpeg_retries_antivirus_lock_and_installs_once(self):
        payload = self.ffmpeg_zip()
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(payload)
        original = Path.replace
        calls = []
        def replace(path, target):
            calls.append(path)
            if len(calls) < 3: raise PermissionError("antivirus scan")
            return original(path, target)
        with mock.patch.object(prerequisites.sys, "platform", "win32"), \
                mock.patch.object(prerequisites, "FFMPEG_SHA256", hashlib.sha256(payload).hexdigest()), \
                mock.patch.object(Path, "replace", replace), \
                mock.patch.object(prerequisites.time, "sleep") as sleep:
            tool = prerequisites.ffmpeg(self.root)
            self.assertEqual(prerequisites.ffmpeg(self.root), tool)
        self.assertEqual(Path(tool).read_bytes(), b"ffmpeg")
        self.assertEqual(len(calls), 3)
        self.assertEqual(sleep.call_count, 2)
        self.assertEqual(list((self.root / "private").iterdir()), [])

    def ninja_zip(self):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as archive:
            archive.writestr("ninja.exe", b"ninja")
        return data.getvalue()

    def test_ninja_downloads_verified_binary_once(self):
        payload = self.ninja_zip()
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(payload)
        with mock.patch.object(prerequisites.sys, "platform", "win32"), \
                mock.patch.object(prerequisites.shutil, "which", return_value=None), \
                mock.patch.object(prerequisites, "NINJA_SHA256", hashlib.sha256(payload).hexdigest()):
            tool = prerequisites.ninja(self.root)
            self.assertEqual(prerequisites.ninja(self.root), tool)
        self.assertEqual(tool.read_bytes(), b"ninja")
        self.assertEqual(list((self.root / "private").iterdir()), [])
        self.download.assert_called_once_with(prerequisites.NINJA_URL, timeout=60)

    def test_ninja_uses_path_without_download(self):
        bin_dir = self.root / "path-ninja"
        bin_dir.mkdir(parents=True)
        existing = bin_dir / "ninja.exe"
        existing.write_bytes(b"ninja")
        with mock.patch.object(prerequisites.sys, "platform", "win32"), \
                mock.patch.object(prerequisites.shutil, "which", return_value=str(existing)):
            self.assertEqual(prerequisites.ninja(self.root), existing)
        self.download.assert_not_called()

    def test_prefetch_cmake_downloads_fetches_missing_and_skips_matching(self):
        build_dir = self.root / "build"
        present = build_dir / "present.bin"
        present.parent.mkdir(parents=True)
        present.write_bytes(b"already here")
        present_hash = hashlib.sha256(b"already here").hexdigest()
        missing_bytes = b"fresh download"
        missing_hash = hashlib.sha256(missing_bytes).hexdigest()
        downloads = (
            ("present.bin", "https://example.invalid/present.bin", present_hash),
            ("sub/missing.bin", "https://example.invalid/missing.bin", missing_hash),
        )
        self.download.side_effect = lambda *args, **kwargs: io.BytesIO(missing_bytes)
        with mock.patch.object(prerequisites, "CMAKE_DOWNLOADS", downloads):
            prerequisites.prefetch_cmake_downloads(build_dir, platform_name="win32")
        self.assertEqual((build_dir / "sub/missing.bin").read_bytes(), missing_bytes)
        self.download.assert_called_once_with("https://example.invalid/missing.bin", timeout=60)

    def test_prefetch_cmake_downloads_linux_fetches_sdl3_only_when_system_lacks_it(self):
        build_dir = self.root / "build-linux"
        sdl_bytes, common_bytes = b"sdl3-src", b"smaa-src"
        sdl_dl = (("sdl.tar.gz", "https://example.invalid/sdl.tar.gz",
                   hashlib.sha256(sdl_bytes).hexdigest()),)
        common_dl = (("common.tar.gz", "https://example.invalid/common.tar.gz",
                      hashlib.sha256(common_bytes).hexdigest()),)
        payloads = {"https://example.invalid/sdl.tar.gz": sdl_bytes,
                    "https://example.invalid/common.tar.gz": common_bytes}
        self.download.side_effect = lambda url, **kwargs: io.BytesIO(payloads[url])
        with mock.patch.object(prerequisites, "CMAKE_LINUX_SDL3_DOWNLOAD", sdl_dl), \
                mock.patch.object(prerequisites, "CMAKE_COMMON_DOWNLOADS", common_dl), \
                mock.patch.object(prerequisites, "_has_system_sdl3", return_value=True):
            prerequisites.prefetch_cmake_downloads(build_dir, platform_name="linux")
        self.assertFalse((build_dir / "sdl.tar.gz").exists())
        self.assertEqual((build_dir / "common.tar.gz").read_bytes(), common_bytes)
        with mock.patch.object(prerequisites, "CMAKE_LINUX_SDL3_DOWNLOAD", sdl_dl), \
                mock.patch.object(prerequisites, "CMAKE_COMMON_DOWNLOADS", common_dl), \
                mock.patch.object(prerequisites, "_has_system_sdl3", return_value=False), \
                mock.patch.object(prerequisites, "_find_cached_sdl3_cmake_dir", return_value=None):
            prerequisites.prefetch_cmake_downloads(build_dir, platform_name="linux")
        self.assertEqual((build_dir / "sdl.tar.gz").read_bytes(), sdl_bytes)

    def test_ensure_linux_sdl3_cache_reuses_ready_prefix_and_skips_when_system_has_sdl3(self):
        cache_root = self.root / "xdg-cache"
        with mock.patch.object(prerequisites, "_has_system_sdl3", return_value=True):
            self.assertIsNone(prerequisites.ensure_linux_sdl3_cache(self.root / "build", cache_root=cache_root))
        prefix = prerequisites.linux_sdl3_cache_dir(cache_root)
        cmake_dir = prefix / "lib" / "cmake" / "SDL3"
        cmake_dir.mkdir(parents=True)
        (cmake_dir / "SDL3Config.cmake").write_text("# cached\n", encoding="utf-8")
        (prefix / ".doa2u-sdl3-ready").write_text(prerequisites._linux_sdl3_stamp(), encoding="utf-8")
        with mock.patch.object(prerequisites, "_has_system_sdl3", return_value=False), \
                mock.patch.object(prerequisites.subprocess, "run") as run:
            found = prerequisites.ensure_linux_sdl3_cache(self.root / "build", cache_root=cache_root)
        self.assertEqual(found, cmake_dir)
        run.assert_not_called()
        # A stale stamp invalidates the cached prefix.
        (prefix / ".doa2u-sdl3-ready").write_text("stale\n", encoding="utf-8")
        self.assertIsNone(prerequisites._find_cached_sdl3_cmake_dir(prefix))

    def test_cmake_downloads_stay_in_sync_with_cmakelists(self):
        cmake_text = (Path(__file__).resolve().parents[1] / "recomp-runtime/CMakeLists.txt").read_text(
            encoding="utf-8")
        for rel, url, digest in prerequisites.CMAKE_DOWNLOADS + prerequisites.CMAKE_LINUX_SDL3_DOWNLOAD:
            with self.subTest(rel=rel):
                self.assertIn(digest, cmake_text)
                self.assertIn(url.rsplit("/", 1)[-1], cmake_text)


if __name__ == "__main__":
    unittest.main()
