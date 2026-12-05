# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic checks for the disc view used by boot probes."""
from pathlib import Path
import tempfile
import unittest
import json
import os
import subprocess
from unittest.mock import MagicMock, patch

from extract_iso import private_pattern, redact_private
from package_test import build_launchers
from run_game import open_launcher, prepare_disc, rebuild_after_update, run, runner_path, saved_settings, seed_hdd_cache


def runner(code, output=()):
    """A subprocess.Popen double for the runner: prints output, then exits with code."""
    child = MagicMock(stdout=list(output))
    child.__enter__.return_value = child
    child.wait.return_value = code
    return child


class DiscTests(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "The launchers are Windows executables")
    def test_launcher_saves_every_choice_run_game_reads(self):
        # Reflection builds the real settings form and sets every choice to its first or last
        # option, so a renamed key, a changed type or a wrong value mapping in launcher.cs fails here.
        script = r'''
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms, System.Web.Extensions
$type = [Reflection.Assembly]::LoadFile($env:RECOMP_LAUNCHER_TEST_EXE).GetType('LauncherForm')
$form = $type.GetConstructor([type[]]@([string])).Invoke(@($null))
foreach ($name in 'resolution', 'msaa', 'smaa', 'sharpen', 'ao', 'lighting', 'screen', 'renderer', 'vrr', 'fps', 'surround', 'intro', 'unlock', 'cpuCostumes', 'freeCamera', 'dedication') {
    $row = $type.GetField($name, [Reflection.BindingFlags]'NonPublic, Instance').GetValue($form)
    $row.Index = if ($env:RECOMP_LAUNCHER_TEST_LAST -eq '1') { $row.Names.Length - 1 } else { 0 }
}
# The serializer Game.SaveSettings writes launcher.json with.
$json = (New-Object Web.Script.Serialization.JavaScriptSerializer).Serialize($type.GetMethod('Settings').Invoke($form, $null))
[IO.File]::WriteAllText($env:RECOMP_LAUNCHER_TEST_OUT, $json)
'''
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            build_launchers(root)
            self.assertTrue((root / "DOA2U.exe").is_file())
            (root / "private").mkdir()
            for last, expected in ((True, dict(resolution=2160, msaa=8, smaa=True, sharpen="high", ao=True, lighting="per-pixel", vrr=True, fps=240,
                                                skip_intro=True, surround=True, unlock_all=False, vulkan=True,
                                                d3d12=True, free_camera=True, random_cpu_costumes=True)),
                                   (False, dict(resolution=480, msaa=1, smaa=False, sharpen="off", ao=False, lighting="original", widescreen=False, vrr=False, fps=60,
                                                skip_intro=False, surround=False, unlock_all=True, vulkan=False,
                                                d3d12=False, free_camera=False, random_cpu_costumes=False))):
                env = dict(os.environ, RECOMP_LAUNCHER_TEST_EXE=str(root / "Launcher.exe"),
                           RECOMP_LAUNCHER_TEST_OUT=str(root / "private/launcher.json"),
                           RECOMP_LAUNCHER_TEST_LAST="1" if last else "0")
                result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-STA",
                                         "-ExecutionPolicy", "Bypass", "-Command", script],
                                        env=env, capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 0, result.stderr)
                with patch("run_game.ROOT", root):
                    saved = saved_settings()
                choices = json.loads((root / "private/launcher.json").read_text())
                self.assertEqual(choices["dedicationCard"], not last)
                if last:
                    self.assertEqual(saved.pop("widescreen"), "32:9")  # the last Screen choice
                self.assertEqual(saved, expected)

    @unittest.skipUnless(os.name == "nt", "The launchers are Windows executables")
    def test_launcher_out_of_range_keyboard_port_falls_back_to_p1(self):
        script = r'''
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
$asm = [Reflection.Assembly]::LoadFile($env:RECOMP_LAUNCHER_TEST_EXE)
$asm.GetType('Game').GetField('Root', [Reflection.BindingFlags]'Public, Static').SetValue($null, $env:RECOMP_LAUNCHER_TEST_ROOT)
$type = $asm.GetType('LauncherForm')
$form = $type.GetConstructor([type[]]@([string])).Invoke(@($null))
$row = $type.GetField('keyboardPort', [Reflection.BindingFlags]'NonPublic, Instance').GetValue($form)
"$($row.Index)"
'''
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            build_launchers(root)
            (root / "private").mkdir()
            for raw, expected in ((2, "2"), (9, "0"), (-1, "0")):
                (root / "private/launcher.json").write_text(json.dumps({"keyboardPort": raw}))
                env = dict(os.environ, RECOMP_LAUNCHER_TEST_EXE=str(root / "Launcher.exe"),
                           RECOMP_LAUNCHER_TEST_ROOT=str(root))
                result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-STA",
                                         "-ExecutionPolicy", "Bypass", "-Command", script],
                                        env=env, capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), expected)

    @unittest.skipUnless(os.name == "nt", "The launchers are Windows executables")
    def test_launcher_arrows_move_rows_change_values_and_reach_the_tabs(self):
        script = r'''
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
$type = [Reflection.Assembly]::LoadFile($env:RECOMP_LAUNCHER_TEST_EXE).GetType('LauncherForm')
$form = $type.GetConstructor([type[]]@([string])).Invoke(@($null))
$flags = [Reflection.BindingFlags]'NonPublic, Instance'
$type.GetField('menu', $flags).SetValue($form, 0)
$type.GetField('row', $flags).SetValue($form, 0)
$keyDown = $type.GetMethod('OnKeyDown', $flags)
function Press($key) { $keyDown.Invoke($form, @([Windows.Forms.KeyEventArgs]::new([Windows.Forms.Keys]::$key))) }
$resolution = $type.GetField('resolution', $flags).GetValue($form)
$resolution.Index = 2
# On an action row (Game -> Start Game), Left focuses the vertical rail, Down moves to Video, Right enters Video.
Press Left
$railFromAction = "$($type.GetField('inPage', $flags).GetValue($form))/$($type.GetField('menu', $flags).GetValue($form))"
Press Down; Press Right
$enteredVideo = "$($type.GetField('inPage', $flags).GetValue($form))/$($type.GetField('menu', $flags).GetValue($form))/$($type.GetField('row', $flags).GetValue($form))"
# Inside Video, Right changes Resolution, Down moves to row 1, and Up wraps instead of jumping to the rail.
Press Right; Press Down
$afterDown = $type.GetField('row', $flags).GetValue($form)
Press Up; Press Up
$wrappedInPage = "$($type.GetField('inPage', $flags).GetValue($form))/$($type.GetField('row', $flags).GetValue($form) -gt 0)"
# Backspace returns to the vertical rail, where Down/Up move between pages vertically.
Press Back; Press Down
$afterRailDown = "$($type.GetField('inPage', $flags).GetValue($form))/$($type.GetField('menu', $flags).GetValue($form))"
Press Up; Press Up; Press Up
$afterRailWrap = "$($type.GetField('inPage', $flags).GetValue($form))/$($type.GetField('menu', $flags).GetValue($form))"
"$railFromAction $enteredVideo $($resolution.Index) $afterDown $wrappedInPage $afterRailDown $afterRailWrap"
'''
        with tempfile.TemporaryDirectory() as folder:
            build_launchers(Path(folder))
            env = dict(os.environ, RECOMP_LAUNCHER_TEST_EXE=str(Path(folder) / "Launcher.exe"))
            result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-STA",
                                     "-ExecutionPolicy", "Bypass", "-Command", script],
                                    env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                result.stdout.split(),
                ["False/0", "True/1/0", "3", "1", "True/True", "False/2", "False/5"],
            )

    @unittest.skipUnless(os.name == "nt", "The launchers are Windows executables")
    def test_launcher_logs_show_the_home_folder_and_user_as_tilde(self):
        script = r'''
$ErrorActionPreference = 'Stop'
$type = [Reflection.Assembly]::LoadFile($env:RECOMP_LAUNCHER_TEST_EXE).GetType('Game')
$profileDir = [Environment]::GetFolderPath('UserProfile')
$line = "$profileDir\doa2u " + $profileDir.ToUpper().Replace('\', '/') + " D:\$([Environment]::UserName)\x"
$type.GetMethod('RedactPrivate').Invoke($null, @($line))
'''
        with tempfile.TemporaryDirectory() as folder:
            build_launchers(Path(folder))
            env = dict(os.environ, RECOMP_LAUNCHER_TEST_EXE=str(Path(folder) / "Launcher.exe"))
            result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive",
                                     "-ExecutionPolicy", "Bypass", "-Command", script],
                                    env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.strip(), r"~\doa2u ~ D:\~\x")

    def test_logs_show_the_home_folder_and_user_as_tilde(self):
        windows = private_pattern("E:\\Profiles\\Ann", "ann.b")
        for line, expected in ((r"open E:\Profiles\Ann\doa2u\.recomp-storage", r"open ~\doa2u\.recomp-storage"),
                               ("open e:/profiles/ann/doa2u", "open ~/doa2u"),
                               (r"D:\ANN.B\games and E:/x/Ann/y", r"D:\~\games and E:/x/~/y"),
                               (r"E:\Profiles\Anna\x and Annex", r"E:\Profiles\Anna\x and Annex")):
            self.assertEqual(redact_private(line, windows), expected)
        posix = private_pattern("/srv/ann/", "ann")
        self.assertEqual(redact_private("/srv/ann/x /run/media/ann/USB", posix), "~/x /run/media/~/USB")
        self.assertIsNone(private_pattern("/", ""))

    def test_play_keeps_player_saves_and_has_no_deadline_or_script(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "private/program").mkdir(parents=True)
            selected = root / "private/import/game.input"
            selected.parent.mkdir()
            selected.write_bytes(b"synthetic input")
            receipt = dict(recipe=dict(xbe_sha256="hash"), manifest_sha256="hash",
                           ebp_count=0, runner_sha256="hash", vulkan_runner_sha256="hash")
            (root / "private/program/receipt.json").write_text(json.dumps(receipt))
            disc = root / "private/play-disc"
            save = disc / ".recomp-storage/profile"
            save.parent.mkdir(parents=True)
            save.write_text("user save")
            with patch("run_game.ROOT", root), patch("run_game.selected_xbe", return_value=selected), \
                    patch("run_game.program_manifest", return_value=("hash", 0)), \
                    patch("run_game.sha256", return_value="hash"), \
                    patch("run_game.subprocess.Popen") as execute, patch.dict(os.environ):
                os.environ.pop("RECOMP_SHADER_CACHE", None)
                execute.return_value = runner(0, [f"open {Path.home() / 'doa2u'}\n"])
                for height in (480, 720, 1080, 1440, 2160):
                    self.assertEqual(run(None, widescreen=True, msaa=8, smaa=True, sharpen="low", ao=False,
                                         resolution=height, lighting="per-pixel"), 0)
                    env = execute.call_args.kwargs["env"]
                    self.assertEqual([env[name] for name in (
                        "RECOMP_D3D_WIDESCREEN", "RECOMP_D3D_MSAA", "RECOMP_D3D_SMAA",
                        "RECOMP_D3D_SHARPEN", "RECOMP_D3D_AO", "RECOMP_D3D_LIGHTING")],
                        ["1", "8", "1", "0.3", "0", "per-pixel"])
                    self.assertEqual(float(env["RECOMP_D3D_SCALE"]), height / 480)
                self.assertIsNone(execute.return_value.wait.call_args.kwargs["timeout"])
                self.assertEqual(execute.call_args.args[0], [
                    str(runner_path(root)),
                    "--xbe", str(disc / selected.name), "--disc-root", str(disc)])
                self.assertEqual(run(None, skip_intro=True), 0)
                self.assertEqual(execute.call_args.args[0][-1], "--skip-intro")
                self.assertEqual(run(None, unlock_all=False), 0)
                self.assertEqual(execute.call_args.args[0][-1], "--no-unlock-all")
                self.assertEqual(run(None, surround=True, free_camera=True, random_cpu_costumes=True), 0)
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_AUDIO_SURROUND"], "1")
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_FREE_CAMERA"], "1")
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_RANDOM_CPU_COSTUMES"], "1")
                self.assertEqual(run(None, vrr=True, dump_textures="png", fps=120), 0)
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_D3D_VRR"], "1")
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_D3D_FPS"], "120")
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_TEXTURE_DUMP"], "png")
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_LAUNCHER_SETTINGS"],
                                 str(root / "private/launcher.json"))
                # The shader cache follows the root like every other private path.
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_SHADER_CACHE"],
                                 str(root / "private/shader-cache"))
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_KEYBOARD_SETTINGS"],
                                 str(root / "private/keyboard.json"))
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_CONTROLLER_SETTINGS"],
                                 str(root / "private/controller.json"))
                self.assertEqual(run(None, vulkan=True), 0)
                self.assertEqual(execute.call_args.args[0][0], str(runner_path(root, vulkan=True)))
                self.assertNotIn("SDL_GPU_DRIVER", execute.call_args.kwargs["env"])
                # Direct3D 12 runs the SDL_GPU runner too, with SDL's driver chosen for this child only.
                self.assertEqual(run(None, d3d12=True), 0)
                if os.name == "nt":
                    self.assertEqual(execute.call_args.args[0][0], str(runner_path(root, vulkan=True)))
                    self.assertEqual(execute.call_args.kwargs["env"]["SDL_GPU_DRIVER"], "direct3d12")
                else:
                    self.assertEqual(execute.call_args.args[0][0], str(runner_path(root)))
                    self.assertNotIn("SDL_GPU_DRIVER", execute.call_args.kwargs["env"])
                self.assertNotIn("SDL_GPU_DRIVER", os.environ)
                (root / "private/dedication.bmp").write_bytes(b"card")
                self.assertEqual(run(None), 0)
                self.assertEqual(execute.call_args.kwargs["env"]["RECOMP_DEDICATION_CARD"],
                                 str(root / "private/dedication.bmp"))
                self.assertEqual(run(None, hide_dedication=True), 0)
                self.assertNotIn("RECOMP_DEDICATION_CARD", execute.call_args.kwargs["env"])
                # A photo without a card lets run_game build it; this synthetic disc fails
                # that build, which stays a skipped card rather than a failed run.
                (root / "private/dedication.bmp").unlink()
                (root / "private/dedication-photo.jpg").write_bytes(b"photo")
                self.assertEqual(run(None), 0)
                # A soft-reset relaunch starts one more runner in the same session log.
                execute.reset_mock()
                execute.side_effect = [runner(4), runner(0)]
                self.assertEqual(run(None), 0)
                self.assertEqual(execute.call_count, 2)
            self.assertEqual(save.read_text(), "user save")
            logs = list((root / "private/play-logs").glob("*.log"))
            self.assertEqual(len(logs), 15)
            self.assertIn("runner_sha256=hash", logs[0].read_text())
            # glob's order is the file system's; the relaunch runs print nothing.
            self.assertTrue(any(f"open ~{os.sep}doa2u" in log.read_text() for log in logs))

    def test_soft_reset_keeps_explicit_settings_and_takes_saved_changes(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "private/program").mkdir(parents=True)
            selected = root / "private/import/game.input"
            selected.parent.mkdir()
            selected.write_bytes(b"synthetic input")
            receipt = dict(recipe=dict(xbe_sha256="hash"), manifest_sha256="hash", ebp_count=0, runner_sha256="hash")
            (root / "private/program/receipt.json").write_text(json.dumps(receipt))
            settings = root / "private/launcher.json"
            envs = []

            def start(command, **kwargs):
                # The first runner's PC SETTINGS page saves new choices, then the game soft resets.
                envs.append(kwargs["env"])
                if len(envs) == 1:
                    settings.write_text(json.dumps({"fps": 180, "lighting": "per-pixel"}))
                return runner(4 if len(envs) == 1 else 0)

            def session(**options):
                envs.clear()
                settings.write_text(json.dumps({"fps": 120, "lighting": "original"}))
                self.assertEqual(run(None, **options), 0)
                return [(env.get("RECOMP_D3D_FPS"), env.get("RECOMP_D3D_LIGHTING")) for env in envs]

            with patch("run_game.ROOT", root), patch("run_game.selected_xbe", return_value=selected), \
                    patch("run_game.program_manifest", return_value=("hash", 0)), \
                    patch("run_game.sha256", return_value="hash"), \
                    patch("run_game.subprocess.Popen", side_effect=start), patch.dict(os.environ):
                for name in ("RECOMP_D3D_FPS", "RECOMP_D3D_LIGHTING"):
                    os.environ.pop(name, None)
                # Saved choices changed in the game apply after the soft reset, the frame rate like the rest.
                self.assertEqual(session(saved=True), [("120", "original"), ("180", "per-pixel")])
                # An explicit --fps stays across it; the other saved choices still follow launcher.json.
                self.assertEqual(session(saved=True, fps=240), [("240", "original"), ("240", "per-pixel")])
                # Without --saved only explicit choices are forwarded; the runner reads launcher.json itself.
                self.assertEqual(session(fps=240), [("240", None), ("240", None)])
                self.assertEqual(session(), [(None, None), (None, None)])

    def test_isolated_probe_uses_separate_saves_and_scripted_input(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "private/program").mkdir(parents=True)
            selected = root / "private/import/game.input"
            selected.parent.mkdir()
            selected.write_bytes(b"synthetic input")
            receipt = dict(recipe=dict(xbe_sha256="hash"), manifest_sha256="hash",
                           ebp_count=0, runner_sha256="hash")
            (root / "private/program/receipt.json").write_text(json.dumps(receipt))
            save = root / "private/play-disc/.recomp-storage/profile"
            save.parent.mkdir(parents=True)
            save.write_text("user save")
            with patch("run_game.ROOT", root), patch("run_game.selected_xbe", return_value=selected), \
                    patch("run_game.program_manifest", return_value=("hash", 0)), \
                    patch("run_game.sha256", return_value="hash"), \
                    patch("run_game.subprocess.Popen") as execute:
                execute.return_value = runner(0)
                self.assertEqual(run(1, [30, 100], [200], isolated=True,
                                     buttons_polls=[(3800, 8), (4000, 1)],
                                     analog_polls=[(4500, 3), (4600, 1)],
                                     widescreen=False, msaa=1, smaa=False, sharpen="high", ao=True), 0)
                env = execute.call_args.kwargs["env"]
                self.assertEqual([env[name] for name in (
                    "RECOMP_D3D_WIDESCREEN", "RECOMP_D3D_MSAA", "RECOMP_D3D_SMAA",
                    "RECOMP_D3D_SHARPEN", "RECOMP_D3D_AO")], ["0", "1", "0", "1.0", "1"])
                command = execute.call_args.args[0]
                self.assertEqual(command[command.index("--disc-root") + 1],
                                 str(root / "private/probe-disc"))
                self.assertIn("--input-script-only", command)
                self.assertEqual(command[-12:-6], ["--input-buttons-pulse-at", "3800", "8",
                                                  "--input-buttons-pulse-at", "4000", "1"])
                self.assertEqual(command[-6:], ["--input-analog-pulse-at", "4500", "3",
                                               "--input-analog-pulse-at", "4600", "1"])
            self.assertEqual(save.read_text(), "user save")
            self.assertFalse((root / "private/probe-disc/.recomp-storage").exists())

    def test_saved_settings_read_the_launcher_choices_and_skip_invalid_ones(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "private").mkdir()
            settings = root / "private/launcher.json"
            with patch("run_game.ROOT", root):
                self.assertEqual(saved_settings(), {})
                settings.write_text(json.dumps({"height": 1080, "msaa": 4, "smaa": False, "sharpen": "medium",
                    "ambientOcclusion": True, "lighting": "per-pixel",
                    "widescreen": True, "vrr": True, "skipIntro": True, "surround": True, "unlockAll": False,
                    "freeCamera": True, "randomCpuCostumes": True, "textureDump": "dds"}),
                    encoding="utf-8")
                self.assertEqual(saved_settings(), {"resolution": 1080, "msaa": 4, "smaa": False,
                    "sharpen": "medium", "ao": True, "lighting": "per-pixel", "dump_textures": "dds",
                    "widescreen": True, "vrr": True, "skip_intro": True, "surround": True, "unlock_all": False,
                    "free_camera": True, "random_cpu_costumes": True})
                # A launcher before the 8x cap could save 32x.
                settings.write_text(json.dumps({"msaa": 32}), encoding="utf-8")
                self.assertEqual(saved_settings(), {"msaa": 8})
                settings.write_text(json.dumps({"vulkan": True, "d3d12": True}), encoding="utf-8")
                self.assertEqual(saved_settings(), {"vulkan": True, "d3d12": True})
                settings.write_text(json.dumps({"fps": 180}), encoding="utf-8")
                self.assertEqual(saved_settings(), {"fps": 180})
                settings.write_text(json.dumps({"fps": 144}), encoding="utf-8")
                self.assertEqual(saved_settings(), {})
                # An older PC SETTINGS page wrote only "vulkan", so Direct3D 11 there can leave d3d12 behind.
                settings.write_text(json.dumps({"vulkan": False, "d3d12": True}), encoding="utf-8")
                self.assertEqual(saved_settings(), {"vulkan": False, "d3d12": False})
                settings.write_text(json.dumps({"vulkan": True}), encoding="utf-8")
                self.assertEqual(saved_settings(), {"vulkan": True})
                settings.write_text(json.dumps({"height": 900, "msaa": 3, "widescreen": "yes"}),
                    encoding="utf-8")
                self.assertEqual(saved_settings(), {})
                for screen, expected in (("16:10", "16:10"), ("32:9", "32:9"), ("3440:1440", "3440:1440"), ("4:3", False),
                                         ("16:9", "16:9"), ("5:1", True), ("wide", True)):
                    settings.write_text(json.dumps({"widescreen": True, "screen": screen}), encoding="utf-8")
                    self.assertEqual(saved_settings(), {"widescreen": expected}, screen)
                settings.write_text(json.dumps({"sharpen": "bogus", "textureDump": "off", "lighting": "bogus"}),
                    encoding="utf-8")
                self.assertEqual(saved_settings(), {})
                settings.write_text("{", encoding="utf-8")
                self.assertEqual(saved_settings(), {})

    def test_runner_path_follows_the_build_generator(self):
        root = Path("/checkout")
        expected = ("build/recomp-program-mingw/recomp_program_runner.exe" if os.name == "nt"
            else "build/recomp-program/recomp_program_runner")
        self.assertEqual(runner_path(root), root / expected)
        vulkan = ("build/recomp-program-mingw/recomp_program_runner_vulkan.exe" if os.name == "nt"
            else "build/recomp-program/recomp_program_runner")
        self.assertEqual(runner_path(root, vulkan=True), root / vulkan)

    def test_rejects_invalid_start_polls_before_reading_inputs(self):
        for polls in ([0], [-1], [2**64], [1, 2, 3, 4, 5]):
            with self.assertRaisesRegex(ValueError, "Start polls"):
                run(1, polls)

    def test_rejects_invalid_msaa_before_reading_inputs(self):
        for samples in (0, -1, 3, 16, 32, 64):
            with self.assertRaisesRegex(ValueError, "MSAA"):
                run(1, msaa=samples)

    def test_rejects_invalid_resolution_before_reading_inputs(self):
        for height in (0, -1, 481, 4320):
            with self.assertRaisesRegex(ValueError, "Resolution"):
                run(1, resolution=height)

    def test_rejects_invalid_fps_before_reading_inputs(self):
        for rate in (0, 30, 90, 144, 300):
            with self.assertRaisesRegex(ValueError, "FPS"):
                run(1, fps=rate)

    def test_rejects_invalid_button_polls_before_reading_inputs(self):
        for polls in ([(0, 8)], [(-1, 8)], [(2**64, 8)], [(1, 0)], [(1, 256)],
                      [(1, -1)], [(1, 8)] * 1025):
            with self.assertRaisesRegex(ValueError, "Button polls"):
                run(1, buttons_polls=polls)

    def test_rejects_invalid_analog_polls_before_reading_inputs(self):
        for polls in ([(0, 3)], [(-1, 3)], [(2**64, 3)], [(1, -1)], [(1, 8)],
                      [(1, 3)] * 1025):
            with self.assertRaisesRegex(ValueError, "Analog polls"):
                run(1, analog_polls=polls)

    def test_links_files_and_keeps_source_saves_out(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source, disc = root / "source", root / "play"
            (source / "nested").mkdir(parents=True)
            (source / "nested/payload.txt").write_text("synthetic content")
            (source / ".recomp-storage").mkdir()
            (source / ".recomp-storage/save.txt").write_text("source save")
            prepare_disc(source, disc)
            self.assertTrue((source / "nested/payload.txt").samefile(disc / "nested/payload.txt"))
            self.assertFalse((disc / ".recomp-storage").exists())
            (disc / "local-save.txt").write_text("play save")
            prepare_disc(source, disc)
            self.assertEqual((disc / "local-save.txt").read_text(), "play save")

    def test_interrupted_staging_is_rebuilt(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source, disc = root / "source", root / "play"
            source.mkdir()
            (source / "payload.txt").write_text("synthetic content")
            (root / "play.tmp").mkdir()
            (root / "play.tmp/partial.txt").write_text("half copied")
            prepare_disc(source, disc)
            self.assertFalse((root / "play.tmp").exists())
            self.assertEqual(sorted(path.name for path in disc.iterdir()), ["payload.txt"])

    def test_copies_the_disc_when_the_drive_has_no_hardlinks(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            source, disc = root / "source", root / "play"
            source.mkdir()
            (source / "payload.txt").write_text("synthetic content")
            error = OSError(1, "Incorrect function")
            with patch("run_game.os.link", side_effect=error):
                prepare_disc(source, disc)
            self.assertFalse((root / "play.tmp").exists())
            self.assertEqual((disc / "payload.txt").read_text(), "synthetic content")
            self.assertFalse((source / "payload.txt").samefile(disc / "payload.txt"))

    def test_seeds_hdd_cache_with_copies_and_replaces_partial_archives(self):
        with tempfile.TemporaryDirectory() as folder:
            disc = Path(folder)
            # Real extracted discs use an uppercase folder; Linux must still find it.
            (disc / "DOA2").mkdir()
            for name in ("voice.afs", "datahdd.afs", "datahdd2.afs"):
                (disc / "DOA2" / name).write_bytes(name.encode() * 3)
            cache = disc / ".recomp-storage/partition5"
            cache.mkdir(parents=True)
            (cache / "datahdd.afs").write_bytes(b"partial")
            (cache / "voice.afs").write_bytes(b"x" * len(b"voice.afs" * 3))
            seed_hdd_cache(disc)
            self.assertEqual((cache / "datahdd.afs").read_bytes(), b"datahdd.afs" * 3)
            self.assertEqual((cache / "datahdd2.afs").read_bytes(), b"datahdd2.afs" * 3)
            # A complete-size archive is the game's own install; it is kept.
            self.assertEqual((cache / "voice.afs").read_bytes(), b"x" * 27)
            self.assertFalse((cache / "datahdd2.afs").samefile(disc / "DOA2/datahdd2.afs"))
            self.assertEqual(list(cache.glob("*.tmp")), [])

    def test_rejects_a_stale_runner_before_preparing_disc(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "private/program").mkdir(parents=True)
            selected = root / "private/synthetic.input"
            selected.write_bytes(b"synthetic input")
            runner = runner_path(root)
            runner.parent.mkdir(parents=True)
            runner.write_bytes(b"stale runner")
            receipt = dict(recipe=dict(xbe_sha256="input-hash"),
                           manifest_sha256="program-hash", ebp_count=0,
                           runner_sha256="expected-runner-hash")
            (root / "private/program/receipt.json").write_text(json.dumps(receipt))
            with patch("run_game.ROOT", root), patch("run_game.selected_xbe", return_value=selected), \
                    patch("run_game.program_manifest", return_value=("program-hash", 0)), \
                    patch("run_game.sha256", side_effect=lambda p: "input-hash" if p == selected else "different"), \
                    patch("run_game.prepare_disc") as prepare:
                with self.assertRaisesRegex(ValueError, "Runner differs"):
                    run(1)
                del receipt["runner_sha256"]
                (root / "private/program/receipt.json").write_text(json.dumps(receipt))
                with self.assertRaisesRegex(ValueError, "has no runner"):
                    run(1)
                if os.name == "nt":
                    # A build from before the Vulkan renderer asks for a rebuild.
                    with self.assertRaisesRegex(ValueError, "no Vulkan renderer"):
                        run(1, vulkan=True)
                prepare.assert_not_called()

    def test_an_update_builds_again_before_playing(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            receipt_path = root / "private/program/receipt.json"
            receipt_path.parent.mkdir(parents=True)
            receipt_path.write_text(json.dumps(dict(version="0.5.0")))
            def built(command, cwd):
                receipt_path.write_text(json.dumps(dict(version="0.6.0")))
                return 0

            with patch("run_game.ROOT", root), patch("run_game.on_steamos", return_value=False), \
                    patch("run_game.subprocess.call", side_effect=built) as call:
                rebuild_after_update(receipt_path)  # a source checkout has no VERSION
                (root / "VERSION").write_text("0.5.0\n")
                rebuild_after_update(receipt_path)
                call.assert_not_called()
                (root / "VERSION").write_text("0.6.0\n")
                rebuild_after_update(receipt_path)
                # --update pins Capstone and checks the validated program, as an ISO build does.
                self.assertEqual(call.call_args.args[0][-2:], [str(root / "tools/build_game.py"), "--update"])
                rebuild_after_update(receipt_path)  # the receipt now names 0.6.0: one rebuild only
                self.assertEqual(call.call_count, 1)
                receipt_path.write_text(json.dumps(dict(version="0.5.0")))
                call.side_effect = None
                call.return_value = 1
                with self.assertRaisesRegex(ValueError, "update to 0.6.0 failed"):
                    rebuild_after_update(receipt_path)
                # SteamOS has no compiler: its container script builds.
                with patch("run_game.on_steamos", return_value=True), self.assertRaises(ValueError):
                    rebuild_after_update(receipt_path)
                self.assertEqual(call.call_args.args[0], [str(root / "build_steamdeck.sh"), "--update"])

    def test_launcher_without_a_build_asks_for_the_iso(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            with patch("run_game.ROOT", root):
                with self.assertRaisesRegex(ValueError, "not built yet.*build_game.sh"):
                    open_launcher()
                (root / "private/program").mkdir(parents=True)
                (root / "private/program/receipt.json").write_text("{}")
                with self.assertRaisesRegex(ValueError, "is missing; rebuild"):
                    open_launcher()


if __name__ == "__main__":
    unittest.main()
