# SPDX-License-Identifier: GPL-3.0-or-later
import os
import struct
import subprocess
import tempfile
import unittest
from unittest import mock
from pathlib import Path
from types import SimpleNamespace

import import_soundtrack as soundtrack


def xdvdfs_image(path, files, base=0):
    """A tiny Xbox disc image: a root directory holding files {name: bytes} and SOUND/<name> for paths with '/'."""
    sector = soundtrack.SECTOR
    image = bytearray(base + 40 * sector)
    data_at = 36

    def directory(entries):
        """entries: [(name, sector, size, is_dir)] as a right-leaning tree."""
        table = bytearray()
        for i, (name, start, size, is_dir) in enumerate(entries):
            raw = name.encode()
            length = 14 + len(raw)
            length += (-length) % 4
            right = (len(table) + length) // 4 if i + 1 < len(entries) else 0
            table += struct.pack("<HHIIBB", 0, right, start, size, 0x10 if is_dir else 0x80, len(raw)) + raw
            table += b"\xff" * (length - 14 - len(raw))
        return bytes(table)

    root, sub = [], []
    for name, content in files.items():
        start = data_at
        data_at += (len(content) + sector - 1) // sector
        image[base + start * sector:base + start * sector + len(content)] = content
        if "/" in name:
            sub.append((name.split("/")[1], start, len(content), False))
        else:
            root.append((name, start, len(content), False))
    if sub:
        table = directory(sub)
        image[base + 34 * sector:base + 34 * sector + len(table)] = table
        root.append(("SOUND", 34, len(table), True))
    table = directory(root)
    image[base + 33 * sector:base + 33 * sector + len(table)] = table
    image[base + 32 * sector:base + 32 * sector + 28] = soundtrack.MAGIC + struct.pack("<II", 33, len(table))
    with open(path, "wb") as file:
        file.write(image)


def afs(entries):
    head = b"AFS\0" + struct.pack("<I", len(entries))
    offset, body, table = 2048, b"", b""
    for entry in entries:
        table += struct.pack("<II", offset, len(entry))
        body += entry + bytes((-len(entry)) % 2048)
        offset += len(entry) + (-len(entry)) % 2048
    head += table
    return head + bytes(2048 - len(head)) + body


def xbe_image(blobs, base=0x40000000):
    """An XBE whose data section holds blobs {offset in it: bytes}: a table's address
    is base + 0x400 + offset."""
    size = 0x400 + max(offset + len(blob) for offset, blob in blobs.items())
    data = bytearray(size)
    data[:4] = b"XBEH"
    struct.pack_into("<I", data, 0x104, base)
    struct.pack_into("<II", data, 0x11C, 2, base + 0x200)
    struct.pack_into("<IIIII", data, 0x200, 0, base, 0x400, 0, 0x400)
    struct.pack_into("<IIIII", data, 0x238, 0, base + 0x400, size - 0x400, 0x400, size - 0x400)
    for offset, blob in blobs.items():
        data[0x400 + offset:0x400 + offset + len(blob)] = blob
    return bytes(data)


class NameTests(unittest.TestCase):
    def test_doa4_names(self):
        self.assertEqual(soundtrack.doa4_name("bgm_aya"), "Ayane")
        self.assertEqual(soundtrack.doa4_name("rmx_kas"), "Kasumi (Remix)")
        self.assertEqual(soundtrack.doa4_name("bgm_hel_doa2"), "Helena (DOA2)")
        self.assertEqual(soundtrack.doa4_name("bgm_select"), "Character Select")
        self.assertEqual(soundtrack.doa4_name("bgm_spa"), "Spartan-458")

    def test_group_names(self):
        self.assertEqual(soundtrack.group_name(["rmx_kas", "rmx_alp"]), "Kasumi / Alpha-152 (Remix)")
        self.assertEqual(soundtrack.group_name(["bgm_bas", "bgm_bas_doa2", "bgm_bas_doa3"]), "Bass")
        self.assertEqual(soundtrack.group_name(["bgm_select", "bgm_ups"]), "Character Select")

    def test_doax_names_follow_the_sound_test_order(self):
        self.assertEqual(len(soundtrack.DOAX_TRACKS), 23)
        self.assertEqual(soundtrack.DOAX_TRACKS[0], "Give me a reason - Aswad")
        self.assertEqual(soundtrack.DOAX_TRACKS[10], "How crazy are you? - Meja")
        self.assertEqual(soundtrack.DOAX_TRACKS[-1], "Bgm Shop0")

    def test_doa1u_and_movie_names_come_from_their_codes(self):
        code, name = next(iter(soundtrack.DOA1_CODES.items()))
        self.assertEqual(soundtrack.doa1u_name(f"{code}_sng.adx"), name)
        self.assertEqual(soundtrack.doa1u_name(f"{code}_lose.adx"), name + " (Lose)")
        self.assertEqual(soundtrack.doa1u_name(f"{code}_lose2.adx"), name + " (Lose 2)")
        self.assertEqual(soundtrack.doa1u_name("xyz_sng.adx"), "Xyz Sng")
        code, name = next(iter(soundtrack.DOA3_CODES.items()))
        self.assertEqual(soundtrack.movie_name(f"mv_{code}.sfd"), f"{name}'s Ending")
        self.assertEqual(soundtrack.movie_name("op_movie.sfd"), "Op Movie")
        self.assertEqual(soundtrack.movie_name("GAME_G4.sfd"), "Game G4")


class ImportFailureTests(unittest.TestCase):
    def test_cue_and_labels_cannot_inject_paths_or_records(self):
        self.assertEqual(soundtrack.safe_cue("x/../../bad\n\t"), "x_______bad__")
        self.assertLessEqual(len(soundtrack.safe_cue("x" * 200)), 48)
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album\nInjected", [("01.adx", -1, -1, "Name\tOther\nRow")])
            lines = Path(folder, "tracks.txt").read_text().splitlines()
            self.assertEqual(len(lines), 3)
            self.assertEqual(len(lines[2].split("\t")), 4)
            with self.assertRaises(ValueError):
                soundtrack.write_tracks(folder, "Album", [("x/../bad.adx", -1, -1, "Name")])

    def test_failed_level_is_retried_and_no_completion_mark_is_written(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", -1, -1, "One"), ("two.adx", -1, -1, "Two")])
            for name in ("one.adx", "two.adx"): Path(folder, name).write_bytes(b"old")
            def encode(args, **kwargs):
                if args[-2].endswith("two.adx") and fail[0]:
                    return SimpleNamespace(returncode=1, stderr="disk full", stdout="")
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")
            fail = [True]
            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 1)
                self.assertNotIn("#level", Path(folder, "tracks.txt").read_text())
                self.assertEqual(Path(folder, "two.adx").read_bytes(), b"old")
                fail[0] = False
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 2)
                self.assertIn("#level", Path(folder, "tracks.txt").read_text())
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)

    def test_a_failed_level_leaves_every_track_and_the_rerun_input_alone(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", -1, -1, "One"), ("two.adx", -1, -1, "Two")])
            originals = {"one.adx": b"original one", "two.adx": b"original two"}
            for name, content in originals.items():
                Path(folder, name).write_bytes(content)
            seen = []
            fail = [True]

            def encode(args, **kwargs):
                seen.append((os.path.basename(args[-2]), Path(args[-2]).read_bytes()))
                if fail[0] and args[-2].endswith("two.adx"):
                    return SimpleNamespace(returncode=1, stderr="disk full", stdout="")
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 1)
            self.assertCountEqual(seen, [(name, originals[name]) for name in ("one.adx", "two.adx")])
            for name, content in originals.items():
                self.assertEqual(Path(folder, name).read_bytes(), content)
            self.assertEqual(sorted(path.name for path in Path(folder).iterdir()),
                             ["one.adx", "tracks.txt", "two.adx"])
            self.assertNotIn("#level", Path(folder, "tracks.txt").read_text())
            # The rerun levels the originals again, never a track that was already levelled.
            seen.clear()
            fail[0] = False
            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 2)
            self.assertCountEqual(seen, [(name, originals[name]) for name in ("one.adx", "two.adx")])
            for name in originals:
                self.assertEqual(Path(folder, name).read_bytes(), b"levelled")
            self.assertIn("#level", Path(folder, "tracks.txt").read_text())

    def test_a_replace_cut_short_is_finished_by_the_rerun_not_levelled_again(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", -1, -1, "One"), ("two.adx", -1, -1, "Two")])
            for name in ("one.adx", "two.adx"):
                Path(folder, name).write_bytes(b"original")

            def encode(args, **kwargs):
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            replace = os.replace

            def locked(source, target):
                if source.endswith("two.adx.level"):
                    raise PermissionError("open elsewhere")
                replace(source, target)

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode), \
                    mock.patch.object(soundtrack.os, "replace", side_effect=locked):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 2)  # said, not raised
            self.assertEqual(Path(folder, "one.adx").read_bytes(), b"levelled")
            self.assertEqual(Path(folder, "two.adx").read_bytes(), b"original")
            # A rerun while the track is still open says so and goes on to the other albums.
            with mock.patch.object(soundtrack.os, "replace", side_effect=locked):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            self.assertEqual(Path(folder, "two.adx").read_bytes(), b"original")
            self.assertIn("#level", Path(folder, "tracks.txt").read_text())
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            run.assert_not_called()
            for name in ("one.adx", "two.adx"):
                self.assertEqual(Path(folder, name).read_bytes(), b"levelled")
            self.assertEqual(sorted(path.name for path in Path(folder).iterdir()),
                             ["one.adx", "tracks.txt", "two.adx"])

    def test_import_rejects_negative_wave_indices_and_sanitizes_cue_files(self):
        sound = b"KBDSbgm_stream" + bytes(100)
        source = mock.Mock()
        source.read.side_effect = lambda name: b"bank" if name.endswith(".xwb") else afs([sound])
        with tempfile.TemporaryDirectory() as folder, \
                mock.patch.object(soundtrack, "wave_bank", return_value=[(0, 4, 2, 48000, 1)]), \
                mock.patch.object(soundtrack, "cue_tracks", return_value=[("bad", -1, None, False), ("bgm_x/../evil\n", 0, None, False)]), \
                mock.patch.object(soundtrack, "decode", return_value=bytes(4)), \
                mock.patch.object(soundtrack, "import_movies"), \
                mock.patch.object(soundtrack, "level_album"), \
                mock.patch.object(soundtrack.subprocess, "run") as run:
            self.assertEqual(soundtrack.import_doa4(source, folder, "ffmpeg", None), 1)
            lines = Path(folder, "doa4", "tracks.txt").read_text().splitlines()
            self.assertEqual(len(lines), 3)
            self.assertTrue(lines[2].startswith("01_bgm_x____evil_.adx\t"))
            self.assertEqual(run.call_count, 1)

    def test_level_album_leaves_track_names_outside_the_album_alone(self):
        with tempfile.TemporaryDirectory() as base:
            folder = os.path.join(base, "album")
            os.makedirs(folder)
            outside = Path(base, "outside.adx")
            outside.write_bytes(b"outside")
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                for name in ("../outside.adx", str(outside.resolve()), "sub/outside.adx", ".", ".."):
                    Path(folder, "tracks.txt").write_text(
                        f"#title\tAlbum\n{name}\t-1\t-1\tEscape\n", encoding="utf-8")
                    self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
                    # Nothing was levelled, so the album is not marked done for good.
                    self.assertNotIn("#level", Path(folder, "tracks.txt").read_text())
            run.assert_not_called()
            self.assertEqual(outside.read_bytes(), b"outside")

    def test_an_album_of_no_usable_rows_is_levelled_once_the_names_are_fixed(self):
        with tempfile.TemporaryDirectory() as folder:
            Path(folder, "one.adx").write_bytes(b"old")
            path = Path(folder, "tracks.txt")
            path.write_text("#title\tAlbum\nbad name.adx\t-1\t-1\tOne\n", encoding="utf-8")
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            run.assert_not_called()
            self.assertNotIn("#level", path.read_text())
            path.write_text("#title\tAlbum\none.adx\t-1\t-1\tOne\n", encoding="utf-8")

            def encode(args, **kwargs):
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode) as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 1)
            self.assertIn("#level", path.read_text())
            self.assertEqual(Path(folder, "one.adx").read_bytes(), b"levelled")

    def test_level_album_hands_tracks_txt_loops_to_the_encoder(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [
                ("one.adx", 1000, 5000, "One"), ("two.adx", -2, -2, "Two"), ("three.adx", -1, -1, "Three")])
            for name in ("one.adx", "two.adx", "three.adx"):
                Path(folder, name).write_bytes(b"old")
            calls = []

            def encode(args, **kwargs):
                calls.append(args)
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 3)
            by_track = {os.path.basename(args[-2]): args[:-2] for args in calls}
            # A loop only tracks.txt knows reaches the header; -2 keeps it absent; -1 leaves it to the file.
            self.assertEqual(by_track["one.adx"][3:5], ["1000", "5000"])
            self.assertEqual(by_track["two.adx"][3:5], ["-2", "-2"])
            self.assertEqual(by_track["three.adx"][3:5], [])
            text = Path(folder, "tracks.txt").read_text()
            # The levelled file's header now holds the loop, so the row stops naming it.
            self.assertIn("one.adx\t-1\t-1\tOne", text)
            self.assertIn("two.adx\t-2\t-2\tTwo", text)
            self.assertIn("three.adx\t-1\t-1\tThree", text)
            self.assertIn(f"#level\t{soundtrack.LEVEL_DB}\tloop", text)

    def test_an_album_levelled_before_loops_were_kept_only_takes_the_new_mark(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", -1, -1, "One"), ("two.adx", -2, -2, "Two")])
            for name in ("one.adx", "two.adx"):
                Path(folder, name).write_bytes(b"old")
            mark = Path(folder, "tracks.txt").read_text().replace(
                "#title\tAlbum", f"#title\tAlbum\n#level\t{soundtrack.LEVEL_DB}")
            Path(folder, "tracks.txt").write_text(mark, encoding="utf-8")
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            run.assert_not_called()
            text = Path(folder, "tracks.txt").read_text()
            self.assertIn(f"#level\t{soundtrack.LEVEL_DB}\tloop", text)
            self.assertEqual(text.count("#level"), 1)
            self.assertEqual(Path(folder, "one.adx").read_bytes(), b"old")

    def test_an_album_levelled_before_loops_were_kept_is_relevelled_for_a_row_that_holds_one(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", 1000, 5000, "One")])
            Path(folder, "one.adx").write_bytes(b"old")
            mark = Path(folder, "tracks.txt").read_text().replace(
                "#title\tAlbum", f"#title\tAlbum\n#level\t{soundtrack.LEVEL_DB}")
            Path(folder, "tracks.txt").write_text(mark, encoding="utf-8")

            def encode(args, **kwargs):
                self.assertEqual(args[3:5], ["1000", "5000"])
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode) as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 1)
            self.assertEqual(run.call_count, 1)
            text = Path(folder, "tracks.txt").read_text()
            self.assertIn("one.adx\t-1\t-1\tOne", text)
            self.assertEqual(text.count("#level"), 1)
            self.assertEqual(Path(folder, "one.adx").read_bytes(), b"levelled")

    def test_a_failed_encoder_keeps_the_rows_loop_points(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", 1000, 5000, "One")])
            Path(folder, "one.adx").write_bytes(b"old")
            failed = SimpleNamespace(returncode=1,
                stderr="its loop 1000..5000 does not fit its 900 samples", stdout="")
            with mock.patch.object(soundtrack.subprocess, "run", return_value=failed):
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            text = Path(folder, "tracks.txt").read_text()
            # The header does not hold it, so the row keeps naming the loop a rerun can retry.
            self.assertIn("one.adx\t1000\t5000\tOne", text)
            self.assertNotIn("#level", text)
            self.assertEqual(Path(folder, "one.adx").read_bytes(), b"old")

    def test_a_legacy_album_relevels_around_a_bad_row_name(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", 1000, 5000, "One")])
            Path(folder, "one.adx").write_bytes(b"old")
            path = Path(folder, "tracks.txt")
            path.write_text(path.read_text().replace(
                "#title\tAlbum", f"#title\tAlbum\n#level\t{soundtrack.LEVEL_DB}") +
                "bad name.adx\t-1\t-1\tBad\n", encoding="utf-8")

            def encode(args, **kwargs):
                self.assertEqual(args[3:5], ["1000", "5000"])
                Path(args[-1]).write_bytes(b"levelled")
                return SimpleNamespace(returncode=0, stderr="", stdout="ok")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode) as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 1)
            self.assertEqual(run.call_count, 1)
            text = path.read_text()
            self.assertIn("one.adx\t-1\t-1\tOne", text)
            self.assertIn("bad name.adx\t-1\t-1\tBad", text)
            self.assertIn(f"#level\t{soundtrack.LEVEL_DB}\tloop", text)

    def test_an_album_with_only_malformed_rows_is_not_marked(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder, "tracks.txt")
            path.write_text("#title\tAlbum\none.adx\t-1\tOne\n", encoding="utf-8")
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            run.assert_not_called()
            self.assertNotIn("#level", path.read_text())

    def test_a_legacy_album_with_a_bad_row_name_only_takes_the_new_mark(self):
        with tempfile.TemporaryDirectory() as folder:
            soundtrack.write_tracks(folder, "Album", [("one.adx", -1, -1, "One")])
            Path(folder, "one.adx").write_bytes(b"old")
            path = Path(folder, "tracks.txt")
            path.write_text(path.read_text().replace(
                "#title\tAlbum", f"#title\tAlbum\n#level\t{soundtrack.LEVEL_DB}") +
                "bad name.adx\t-1\t-1\tBad\n", encoding="utf-8")
            with mock.patch.object(soundtrack.subprocess, "run") as run:
                self.assertEqual(soundtrack.level_album(folder, "encoder"), 0)
            run.assert_not_called()
            text = path.read_text()
            self.assertIn(f"#level\t{soundtrack.LEVEL_DB}\tloop", text)
            self.assertIn("bad name.adx\t-1\t-1\tBad", text)

    def test_only_a_missing_ffmpeg_is_reported_as_ffmpeg(self):
        source = mock.Mock()
        here = tempfile.gettempdir()
        ffmpeg = os.path.join(here, "ffmpeg.exe")
        encoder = os.path.join(here, "recomp_adx_encode.exe")
        scratch = os.path.join(here, "album", "01.adx.level")

        def message(error):
            with mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", "disc.iso"]), \
                    mock.patch.object(soundtrack, "open_source", return_value=source), \
                    mock.patch.object(soundtrack, "detect", return_value="doa4"), \
                    mock.patch.object(soundtrack, "find_ffmpeg", return_value=ffmpeg), \
                    mock.patch.object(soundtrack.subprocess, "run",
                                       return_value=SimpleNamespace(stdout=" ... xma1 ... ")), \
                    mock.patch.object(soundtrack, "import_doa4", side_effect=error):
                with self.assertRaises(SystemExit) as caught:
                    soundtrack.main()
            return str(caught.exception)

        said = message(FileNotFoundError(2, "No such file", ffmpeg))
        self.assertIn("ffmpeg was not found", said)
        self.assertIn("--ffmpeg", said)
        for path in (encoder, scratch):
            said = message(FileNotFoundError(2, "No such file", path))
            self.assertIn(path, said)
            self.assertNotIn("ffmpeg", said)

    def test_missing_ffmpeg_is_fetched_instead_of_failing_the_doa4_import(self):
        source = mock.Mock()
        fetched = os.path.join(tempfile.gettempdir(), "fetched-ffmpeg.exe")
        with mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", "disc.iso"]), \
                mock.patch.object(soundtrack, "open_source", return_value=source), \
                mock.patch.object(soundtrack, "detect", return_value="doa4"), \
                mock.patch.object(soundtrack, "find_ffmpeg", return_value=None), \
                mock.patch.object(soundtrack, "fetch_ffmpeg", return_value=fetched) as fetch, \
                mock.patch.object(soundtrack.subprocess, "run",
                                   return_value=SimpleNamespace(stdout=" ... xma1 ... ")), \
                mock.patch.object(soundtrack, "import_doa4") as doa4:
            self.assertEqual(soundtrack.main(), 0)
        fetch.assert_called_once_with(soundtrack.ROOT)
        doa4.assert_called_once()
        self.assertEqual(doa4.call_args.args[2], fetched)

    def test_a_failed_ffmpeg_fetch_is_reported_before_the_import(self):
        source = mock.Mock()
        with mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", "disc.iso"]), \
                mock.patch.object(soundtrack, "open_source", return_value=source), \
                mock.patch.object(soundtrack, "detect", return_value="doa4"), \
                mock.patch.object(soundtrack, "find_ffmpeg", return_value=None), \
                mock.patch.object(soundtrack, "fetch_ffmpeg",
                                   side_effect=FileNotFoundError(
                                       "ffmpeg was not found: none is bundled in tools/ffmpeg and none is on PATH.")), \
                mock.patch.object(soundtrack, "import_doa4") as doa4:
            with self.assertRaises(SystemExit) as caught:
                soundtrack.main()
        self.assertIn("ffmpeg was not found", str(caught.exception))
        doa4.assert_not_called()

    def test_an_ffmpeg_that_fails_its_probe_is_reported_before_the_import(self):
        for broken, message in ((subprocess.CalledProcessError(1, ["ffmpeg"]), "could not list its decoders"),
                                (PermissionError(13, "Permission denied"), "could not be run"),
                                (OSError(8, "Exec format error"), "could not be run")):
            with self.subTest(broken=type(broken).__name__),                     mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", "disc.iso", "--ffmpeg", "ffmpeg"]),                     mock.patch.object(soundtrack, "open_source", return_value=mock.Mock()),                     mock.patch.object(soundtrack, "detect", return_value="doa4"),                     mock.patch.object(soundtrack.subprocess, "run", side_effect=broken),                     mock.patch.object(soundtrack, "import_doa4") as doa4:
                with self.assertRaises(SystemExit) as caught:
                    soundtrack.main()
                self.assertIn(message, str(caught.exception))
                doa4.assert_not_called()

    def test_missing_encoder_when_levelling_reports_its_path(self):
        with tempfile.TemporaryDirectory() as out:
            os.makedirs(os.path.join(out, "doa3"))
            Path(out, "doa3", "tracks.txt").write_text(
                "#title\tAlbum\n01.adx\t-1\t-1\tOne\n", encoding="utf-8")
            encoder = os.path.join(out, "recomp_adx_encode.exe")
            with mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", "--level", "--out", out]), \
                    mock.patch.object(soundtrack, "find_encoder", return_value=encoder):
                with self.assertRaises(SystemExit) as caught:
                    soundtrack.main()
            self.assertIn(encoder, str(caught.exception))
            self.assertNotIn("ffmpeg", str(caught.exception))

    def test_failed_manifest_replace_keeps_previous_file(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder, "tracks.txt")
            path.write_text("old")
            with mock.patch.object(soundtrack.os, "replace", side_effect=OSError("disk full")):
                with self.assertRaises(OSError): soundtrack.atomic_text(str(path), "new")
            self.assertEqual(path.read_text(), "old")
            self.assertEqual(list(Path(folder).iterdir()), [path])


class DiscTests(unittest.TestCase):
    def test_reads_and_detects_discs(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "doa3.iso")
            xdvdfs_image(path, {"bgm.afs": afs([adx, adx + b"x", b"\x77" * 16]), "voice.afs": b"AFS\0"})
            disc = soundtrack.Xdvdfs(path)
            try:
                self.assertEqual(soundtrack.detect(disc), "doa3")
                self.assertEqual(disc.read("BGM.AFS")[:3], b"AFS")
                self.assertIsNone(disc.find("SOUND/bgm_stream.xwb"))
                out = os.path.join(folder, "out")
                self.assertEqual(soundtrack.import_doa3(disc, out), 2)  # the 16-byte padding entry is left out
            finally:
                disc.close()
            with open(os.path.join(out, "doa3", "tracks.txt"), encoding="utf-8") as file:
                lines = file.read().splitlines()
            self.assertEqual(lines[0], "#title\tDead or Alive 3")
            self.assertEqual(lines[2], "01.adx\t-1\t-1\tKasumi")
            # Renamed tracks keep their names when the disc is imported again.
            with open(os.path.join(out, "doa3", "tracks.txt"), "w", encoding="utf-8") as file:
                file.write("\n".join(lines[:2] + ["01.adx\t-1\t-1\tMy Name"] + lines[3:]) + "\n")
            self.assertEqual(soundtrack.read_names(os.path.join(out, "doa3"))["01.adx"], "My Name")

    def test_sfd_audio(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        pes = lambda sid, payload, head=b"\x0f": b"\0\0\1" + bytes([sid]) + struct.pack(">H", len(head) + len(payload)) + head + payload
        pack = b"\0\0\1\xba\x21" + bytes(7)  # MPEG-1 pack header
        movie = pack + pes(0xE0, b"video") + pes(0xC0, adx[:50], b"\xff\x21" + bytes(4)) + pack + pes(0xC0, adx[50:]) + b"\0\0\1\xb9"
        self.assertEqual(soundtrack.sfd_audio(movie), adx)
        self.assertIsNone(soundtrack.sfd_audio(pack + pes(0xE0, b"video")))

    def test_doa4_and_folders(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "doa4.iso")
            xdvdfs_image(path, {"snd.afs": b"AFS\0", "SOUND/bgm_stream.xwb": b"DNBW"})
            disc = soundtrack.Xdvdfs(path)
            try:
                self.assertEqual(soundtrack.detect(disc), "doa4")
            finally:
                disc.close()
            os.makedirs(os.path.join(folder, "x", "DOA2"))
            open(os.path.join(folder, "x", "DOA2", "bgm.afs"), "wb").close()
            self.assertEqual(soundtrack.detect(soundtrack.Folder(os.path.join(folder, "x"))), "doa2u")
            with self.assertRaises(ValueError):
                soundtrack.Xdvdfs(os.path.join(folder, "x", "DOA2", "bgm.afs"))

    def test_doax_has_its_own_album_and_is_not_doa3(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "doax.iso")
            xdvdfs_image(path, {"bgm.afs": b"AFS\0", "voice.afs": b"AFS\0", "xtalkamp.bin": b"x"})
            image = soundtrack.Xdvdfs(path)
            try:
                self.assertEqual(soundtrack.detect(image), "doaxbv")
            finally:
                image.close()
            # Without xtalkamp.bin, datahdd.afs could be either game's: refused, not
            # filed as DOA3 or DOAXBV.
            other = Path(folder, "other")
            other.mkdir()
            for name in ("bgm.afs", "voice.afs", "datahdd.afs"):
                (other / name).write_bytes(b"AFS\0")
            self.assertIsNone(soundtrack.detect(soundtrack.Folder(str(other))))
            disc = Path(folder, "disc")
            disc.mkdir()
            (disc / "bgm.afs").write_bytes(afs([adx, adx + b"x", b"\x77" * 16]))
            (disc / "voice.afs").write_bytes(b"AFS\0")
            (disc / "xtalkamp.bin").write_bytes(b"x")
            (disc / "5_DOAX_OP1.sfd").write_bytes(movie_image(adx + b"z"))
            source = soundtrack.Folder(str(disc))
            self.assertEqual(soundtrack.detect(source), "doaxbv")
            out = os.path.join(folder, "out")
            self.assertEqual(soundtrack.import_doax(source, out), 3)  # two songs and a movie
            lines = Path(out, "doaxbv", "tracks.txt").read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines[0], "#title\tDead or Alive Xtreme Beach Volleyball")
            self.assertEqual(lines[2], "01.adx\t-1\t-1\tGive me a reason - Aswad")
            self.assertEqual(lines[3], "02.adx\t-1\t-1\tIf it don't fit - B*Witched")
            self.assertEqual(lines[4], "m_5_doax_op1.adx\t-2\t-2\t5 Doax Op1")
            self.assertEqual(Path(out, "doaxbv", "01.adx").read_bytes(), adx)
            # A track renamed in tracks.txt keeps its name when the disc is imported again.
            tracks = Path(out, "doaxbv", "tracks.txt")
            renamed = tracks.read_text(encoding="utf-8").replace("Give me a reason - Aswad", "My Song")
            tracks.write_text(renamed, encoding="utf-8")
            self.assertEqual(soundtrack.import_doax(source, out), 3)
            again = tracks.read_text(encoding="utf-8").splitlines()
            self.assertEqual(again[2], "01.adx\t-1\t-1\tMy Song")
            self.assertEqual(again[3], "02.adx\t-1\t-1\tIf it don't fit - B*Witched")

    def test_doa2u_bgm_afs_is_not_imported_as_doa3(self):
        with tempfile.TemporaryDirectory() as folder:
            doa2 = os.path.join(folder, "DOA2")
            os.makedirs(doa2)
            Path(doa2, "bgm.afs").write_bytes(b"AFS\0" + bytes(20))
            Path(doa2, "voice.afs").write_bytes(b"AFS\0" + bytes(20))
            # Bare DOA2/bgm.afs, or its folder, is DOA2U's music, not DOA3's album. So is the
            # archive when DOA1/Sound sits beside it, one folder up.
            for given in (os.path.join(doa2, "bgm.afs"), doa2):
                source = soundtrack.open_source(given)
                try:
                    self.assertEqual(soundtrack.detect(source), "doa2u")
                finally:
                    source.close()
            os.makedirs(os.path.join(folder, "extraction", "DOA1", "Sound"))
            os.makedirs(os.path.join(folder, "extraction", "DOA2"))
            Path(folder, "extraction", "DOA2", "bgm.afs").write_bytes(b"AFS\0" + bytes(20))
            given = os.path.join(folder, "extraction", "DOA2", "bgm.afs")
            source = soundtrack.open_source(given)
            try:
                self.assertEqual(soundtrack.detect(source), "doa2u")
            finally:
                source.close()
            with mock.patch.object(soundtrack.sys, "argv", ["import_soundtrack.py", given]), \
                    mock.patch.object(soundtrack, "import_doa2u") as doa2u, \
                    mock.patch.object(soundtrack, "import_doa3") as doa3:
                self.assertEqual(soundtrack.main(), 0)
            doa2u.assert_called_once()
            doa3.assert_not_called()

    def test_folders_and_images_list_their_movie_folders(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "disc.iso")
            xdvdfs_image(path, {"bgm.afs": afs([adx]), "SOUND/one.xwb": b"x"})
            disc = soundtrack.Xdvdfs(path)
            try:
                self.assertEqual(disc.list(""), ["bgm.afs"])
                self.assertEqual(disc.list("SOUND"), ["one.xwb"])
                self.assertEqual(disc.list("NOSUCH"), [])
            finally:
                disc.close()
            Path(folder, "movie").mkdir()
            Path(folder, "movie", "b.sfd").write_bytes(b"b")
            Path(folder, "movie", "A.sfd").write_bytes(b"a")
            Path(folder, "movie", "notes.txt").write_bytes(b"n")
            here = soundtrack.Folder(folder)
            self.assertEqual(here.list("movie"), ["A.sfd", "b.sfd", "notes.txt"])
            self.assertEqual(here.list("nosuch"), [])


def movie_image(payload):
    """A Sofdec movie holding one MPEG audio stream: a pack header, the stream, an end code."""
    pes = b"\0\0\1\xc0" + struct.pack(">H", 1 + len(payload)) + b"\x0f" + payload
    return b"\0\0\1\xba\x21" + bytes(7) + pes + b"\0\0\1\xb9"


class XbeTests(unittest.TestCase):
    BASE = 0x40000000
    # A base whose data section holds Doa1.xbe's music table at its own address.
    DOA1_BASE = 0x2DFC00

    def image(self, names, base=None, table=None):
        """An XBE with a pointer table and a name per entry after it."""
        base = self.BASE if base is None else base
        table = base + 0x400 if table is None else table
        entries, blobs, at = [], {table - (base + 0x400): b""}, 0x400
        for name in names:
            entries.append(base + 0x400 + at)
            blobs[at] = name.encode() + b"\0"
            at += 0x40
        blobs[table - (base + 0x400)] = struct.pack(f"<{len(entries) + 1}I", *entries, 0)
        return xbe_image(blobs, base)

    def test_music_table_lists_its_files_in_order(self):
        image = self.image(["aa_sng.adx", "bb_lose.adx"])
        self.assertEqual(soundtrack.xbe_music(image, self.BASE + 0x400), ["aa_sng.adx", "bb_lose.adx"])
        with self.assertRaises(ValueError):
            soundtrack.xbe_music(image, 0x10)  # outside the executable

    def test_doa1u_album_copies_the_executables_music(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            sound = Path(folder, "DOA1", "Sound")
            sound.mkdir(parents=True)
            (sound / "aa_sng.adx").write_bytes(adx)
            (sound / "bb_lose.adx").write_bytes(adx + b"x")
            (sound / "zz_sng.adx").write_bytes(b"not an ADX")
            image = self.image(["aa_sng.adx", "bb_lose.adx", "zz_sng.adx", "../escape.adx"],
                               self.DOA1_BASE, soundtrack.DOA1_TABLE)
            Path(folder, "Doa1.xbe").write_bytes(image)
            out = os.path.join(folder, "out")
            self.assertEqual(soundtrack.import_doa1u(soundtrack.Folder(folder), out), 2)
            lines = Path(out, "doa1u", "tracks.txt").read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines[0], "#title\tDead or Alive Ultimate")
            self.assertEqual(lines[2], "aa_sng.adx\t-1\t-1\tAa Sng")
            self.assertEqual(lines[3], "bb_lose.adx\t-1\t-1\tBb Lose")
            self.assertEqual(Path(out, "doa1u", "aa_sng.adx").read_bytes(), adx)
            self.assertFalse(Path(out, "doa1u", "zz_sng.adx").exists())

    def test_doa1u_album_without_the_executable_is_left_alone(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder, "out")
            (out / "doa1u").mkdir(parents=True)
            (out / "doa1u" / "tracks.txt").write_text("old", encoding="utf-8")
            self.assertEqual(soundtrack.import_doa1u(soundtrack.Folder(folder), str(out)), 0)
            self.assertEqual((out / "doa1u" / "tracks.txt").read_text(encoding="utf-8"), "old")

    def test_movies_are_every_sfd_in_the_folder(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        code, fighter = next(iter(soundtrack.DOA3_CODES.items()))
        ending = f"mv_{code}.sfd"
        with tempfile.TemporaryDirectory() as folder:
            movies = Path(folder, "movie")
            movies.mkdir()
            (movies / "late.sfd").write_bytes(movie_image(adx + b"x"))
            (movies / ending).write_bytes(movie_image(adx))
            (movies / "same.sfd").write_bytes(movie_image(adx))  # its audio is a repeat
            (movies / "DOA4 opening (v2).sfd").write_bytes(movie_image(adx + b"y"))
            (movies / "notes.txt").write_bytes(b"not a movie")
            out = Path(folder, "out")
            out.mkdir()
            tracks = []
            soundtrack.import_movies(soundtrack.Folder(folder), str(out), "movie", {}, tracks)
            # A name the disc chose is sanitised, so tracks.txt can list it.
            self.assertEqual([t[0] for t in tracks],
                             ["m_doa4_opening__v2_.adx", "m_late.adx", f"m_mv_{code}.adx"])
            self.assertEqual([t[3] for t in tracks], ["Doa4 opening (v2)", "Late", f"{fighter}'s Ending"])
            soundtrack.write_tracks(str(out), "Album", tracks)
            self.assertTrue(Path(out, "m_doa4_opening__v2_.adx").is_file())
            self.assertTrue(Path(out, f"m_mv_{code}.adx").is_file())

    def test_movies_whose_names_sanitise_alike_keep_their_own_audio(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            movies = Path(folder, "movie")
            movies.mkdir()
            (movies / "a b.sfd").write_bytes(movie_image(adx + b"x"))
            (movies / "a_b.sfd").write_bytes(movie_image(adx + b"y"))
            out = Path(folder, "out")
            out.mkdir()
            tracks = []
            soundtrack.import_movies(soundtrack.Folder(folder), str(out), "movie", {}, tracks)
            # safe_cue turns the space into _, so the second movie needs a name of its own.
            self.assertEqual([t[0] for t in tracks], ["m_a_b.adx", "m_a_b_2.adx"])
            self.assertEqual([t[3] for t in tracks], ["A b", "A B"])
            self.assertEqual((out / "m_a_b.adx").read_bytes(), adx + b"x")
            self.assertEqual((out / "m_a_b_2.adx").read_bytes(), adx + b"y")

    def test_pipelined_afs_import_levels_tracks_and_keeps_originals_on_failure(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            disc = Path(folder, "disc")
            disc.mkdir()
            (disc / "bgm.afs").write_bytes(afs([adx + b"1", adx + b"2"]))
            (disc / "voice.afs").write_bytes(b"AFS\0")
            (disc / "opening.sfd").write_bytes(movie_image(adx + b"m"))
            out = os.path.join(folder, "out")
            fail = [True]

            def encode(args, **kwargs):
                if fail[0] and args[-2].endswith("m_opening.adx"):
                    return SimpleNamespace(returncode=1, stderr="silent", stdout="")
                Path(args[-1]).write_bytes(b"levelled:" + Path(args[-2]).read_bytes())
                return SimpleNamespace(returncode=0, stderr="", stdout="-20.0 dB -> -17.0 dB (+3.0 dB)")

            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.import_doa3(soundtrack.Folder(str(disc)), out, "encoder"), 3)
            album = Path(out, "doa3")
            self.assertNotIn("#level", (album / "tracks.txt").read_text(encoding="utf-8"))
            self.assertEqual((album / "01.adx").read_bytes(), adx + b"1")
            self.assertEqual((album / "m_opening.adx").read_bytes(), adx + b"m")
            self.assertEqual(sorted(p.name for p in album.iterdir()),
                             ["01.adx", "02.adx", "m_opening.adx", "tracks.txt"])

            fail[0] = False
            with mock.patch.object(soundtrack.subprocess, "run", side_effect=encode):
                self.assertEqual(soundtrack.import_doa3(soundtrack.Folder(str(disc)), out, "encoder"), 3)
            text = (album / "tracks.txt").read_text(encoding="utf-8")
            self.assertIn(soundtrack.LEVEL_MARK, text)
            self.assertEqual((album / "01.adx").read_bytes(), b"levelled:" + adx + b"1")
            self.assertEqual((album / "m_opening.adx").read_bytes(), b"levelled:" + adx + b"m")

    def test_doa4_sound_bank_is_found_without_reading_all_of_snd_afs(self):
        sound = b"KBDS" + bytes(16) + b"bgm_stream" + bytes(80)
        voice = b"DNBW" + bytes(65536)
        with tempfile.TemporaryDirectory() as folder:
            iso = os.path.join(folder, "doa4.iso")
            xdvdfs_image(iso, {"snd.afs": afs([voice, sound]), "SOUND/bgm_stream.xwb": b"DNBW"})
            disc = soundtrack.Xdvdfs(iso)
            try:
                disc_read_at = disc.read_at
                disc_bytes = [0]

                def count_disc_read(path, offset, length):
                    chunk = disc_read_at(path, offset, length)
                    disc_bytes[0] += len(chunk or b"")
                    return chunk

                with mock.patch.object(disc, "read", side_effect=AssertionError("must not read whole snd.afs")), \
                        mock.patch.object(disc, "read_at", side_effect=count_disc_read):
                    self.assertEqual(soundtrack.find_doa4_sound_bank(disc), sound)
                self.assertLess(disc_bytes[0], 4096)
            finally:
                disc.close()
            Path(folder, "snd.afs").write_bytes(afs([voice, sound]))
            extracted = soundtrack.Folder(folder)
            folder_read_at = extracted.read_at
            folder_bytes = [0]

            def count_folder_read(path, offset, length):
                chunk = folder_read_at(path, offset, length)
                folder_bytes[0] += len(chunk or b"")
                return chunk

            with mock.patch.object(extracted, "read", side_effect=AssertionError("must not read whole snd.afs")), \
                    mock.patch.object(extracted, "read_at", side_effect=count_folder_read):
                self.assertEqual(soundtrack.find_doa4_sound_bank(extracted), sound)
            self.assertLess(folder_bytes[0], 4096)

    def test_doa4_with_encoder_levels_bgm_in_one_pass_and_preserves_order(self):
        sound = b"KBDSbgm_stream" + bytes(100)
        source = mock.Mock()
        source.read.side_effect = lambda name: b"bank" if name.endswith(".xwb") else afs([sound])
        source.list.return_value = []
        calls = []

        def fake_run(args, **kwargs):
            calls.append((args, kwargs.get("input")))
            Path(args[-1]).write_bytes(b"adx")
            return SimpleNamespace(returncode=0, stdout="-12.0 dB -> -17.0 dB (-5.0 dB)\n", stderr="")

        with tempfile.TemporaryDirectory() as folder, \
                mock.patch.object(soundtrack, "wave_bank", return_value=[
                    (0, 4, 2, 48000, 100), (4, 4, 2, 48000, 200), (8, 4, 2, 48000, 50)]), \
                mock.patch.object(soundtrack, "cue_tracks", return_value=[
                    ("bgm_zac", 2, None, False), ("bgm_aya", 0, 1, True)]), \
                mock.patch.object(soundtrack, "decode", side_effect=lambda ff, raw, ch, rate, samples: bytes(samples * 4)), \
                mock.patch.object(soundtrack.subprocess, "run", side_effect=fake_run):
            self.assertEqual(soundtrack.import_doa4(source, folder, "ffmpeg", "encoder"), 2)
            lines = Path(folder, "doa4", "tracks.txt").read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(calls), 2)
        by_target = {os.path.basename(args[-1]): (args, data) for args, data in calls}
        self.assertEqual(by_target["01_bgm_aya.adx"][0][:6], ["encoder", "--level", "-17.0", "100", "300", "-"])
        self.assertTrue(by_target["01_bgm_aya.adx"][1].startswith(b"RIFF"))
        self.assertEqual(by_target["02_bgm_zac.adx"][0][:6], ["encoder", "--level", "-17.0", "-2", "-2", "-"])
        self.assertEqual(lines[1], soundtrack.LEVEL_MARK)
        self.assertEqual(lines[3], "01_bgm_aya.adx\t-1\t-1\tAyane")
        self.assertEqual(lines[4], "02_bgm_zac.adx\t-2\t-2\tZack")

    def test_pipelined_import_still_writes_tracks_txt_when_encoder_raises(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            disc = Path(folder, "disc")
            disc.mkdir()
            (disc / "bgm.afs").write_bytes(afs([adx + b"1", adx + b"2"]))
            (disc / "voice.afs").write_bytes(b"AFS\0")
            out = os.path.join(folder, "out")
            missing = os.path.join(folder, "no-such-encoder.exe")
            with self.assertRaises(FileNotFoundError):
                soundtrack.import_doa3(soundtrack.Folder(str(disc)), out, missing)
            album = Path(out, "doa3")
            text = (album / "tracks.txt").read_text(encoding="utf-8")
            self.assertNotIn("#level", text)
            self.assertIn("01.adx\t-1\t-1\tKasumi", text)
            self.assertEqual(sorted(p.name for p in album.iterdir()),
                             ["01.adx", "02.adx", "tracks.txt"])

    def test_doa4_movie_failure_keeps_album_marked_so_bgm_is_not_relevelled(self):
        adx = b"\x80\x00\x00\x20" + bytes(100)
        sound = b"KBDSbgm_stream" + bytes(100)
        with tempfile.TemporaryDirectory() as folder:
            disc = Path(folder, "disc")
            (disc / "SOUND").mkdir(parents=True)
            (disc / "movie").mkdir()
            (disc / "snd.afs").write_bytes(afs([sound]))
            (disc / "SOUND" / "bgm_stream.xwb").write_bytes(b"bank")
            (disc / "movie" / "good.sfd").write_bytes(movie_image(adx + b"g"))
            (disc / "movie" / "silent.sfd").write_bytes(movie_image(adx + b"s"))

            def fake_run(args, **kwargs):
                if args[-2] == "-":
                    Path(args[-1]).write_bytes(b"bgm-levelled")
                    return SimpleNamespace(returncode=0, stdout="-12.0 dB -> -17.0 dB (-5.0 dB)\n", stderr="")
                if args[-2].endswith("m_silent.adx"):
                    return SimpleNamespace(returncode=1, stdout="", stderr="silent")
                Path(args[-1]).write_bytes(b"movie-levelled")
                return SimpleNamespace(returncode=0, stdout="-20.0 dB -> -17.0 dB (+3.0 dB)\n", stderr="")

            with mock.patch.object(soundtrack, "wave_bank", return_value=[(0, 4, 2, 48000, 100)]), \
                    mock.patch.object(soundtrack, "cue_tracks", return_value=[("bgm_aya", 0, None, False)]), \
                    mock.patch.object(soundtrack, "decode", return_value=bytes(400)), \
                    mock.patch.object(soundtrack.subprocess, "run", side_effect=fake_run):
                self.assertEqual(soundtrack.import_doa4(soundtrack.Folder(str(disc)), folder, "ffmpeg", "encoder"), 3)
            album = Path(folder, "doa4")
            text = (album / "tracks.txt").read_text(encoding="utf-8")
            self.assertIn(soundtrack.LEVEL_MARK, text)
            self.assertEqual((album / "01_bgm_aya.adx").read_bytes(), b"bgm-levelled")
            self.assertEqual((album / "m_good.adx").read_bytes(), b"movie-levelled")
            self.assertEqual((album / "m_silent.adx").read_bytes(), adx + b"s")
            self.assertEqual(sorted(p.name for p in album.iterdir()),
                             ["01_bgm_aya.adx", "m_good.adx", "m_silent.adx", "tracks.txt"])
            # A later --level run must not re-level the already-levelled BGM tracks.
            with mock.patch.object(soundtrack.subprocess, "run") as rerun:
                self.assertEqual(soundtrack.level_album(str(album), "encoder"), 0)
            rerun.assert_not_called()


if __name__ == "__main__":
    unittest.main()
