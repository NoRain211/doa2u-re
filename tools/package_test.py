# SPDX-License-Identifier: GPL-3.0-or-later
"""Package a release ZIP (e.g. 0.1-Alpha): source, the pinned lifter and setup tools, no game data."""
# Adapted from committed DOA3 tools/package_test.py at 5747204.
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import time
from xml.sax.saxutils import escape as xml_escape
import zipfile

from build_prerequisites import (LLVM_MINGW, LLVM_MINGW_SHA256, LLVM_MINGW_URL,
                                 NINJA, NINJA_SHA256, NINJA_URL, fetch_verified)
from extract_iso import sha256

ROOT = Path(__file__).resolve().parents[1]
SUBMODULE = "tools/xboxrecomp"
# Netplay pairs builds whose trees match (recomp-runtime/CMakeLists.txt reads NETPLAY), so a hotfix
# to anything else, such as tools or launchers, keeps pairing with the release before it.
NETPLAY_TREES = ("recomp-runtime", "xbe", SUBMODULE)
# A release holds what building and playing need; developer and agent material stays in the repository.
DEV_FILES = {"AGENTS.md", "CONTEXT.md", "README.md", ".gitattributes", ".gitignore", ".gitmodules",
             "private/README.md", "tools/package_test.py", "tools/public_export.py",
             "tools/doa2u/function_status.json", "tools/build_linux_launcher.sh", "tools/matchmaker.py",
             "tools/matchmaker_store.py", "tools/matchmaker_tv.py", "tools/ed25519.py", "tools/matchmaker.service",
             "tools/decomp_audit.py", "tools/desync_diff.py", SUBMODULE}
DEV_PREFIXES = (".github/", "docs/", "tools/test_", "tools/doa2u/ghidra/")
# Files one platform family alone builds, runs or redistributes; recomp-runtime/CMakeLists.txt picks backends by WIN32.
WINDOWS_ONLY = {"tools/launcher.cs", "tools/voice_editor.cs", "tools/jukebox_editor.cs", "tools/launcher-background.jpg", *(f"recomp-runtime/{name}" for name in (
    "audio_output_xaudio2.cpp", "audio_output_xaudio2_test.cpp", "audio_output_xaudio2_host_test.cpp",
    "audio_xtalk_xapo.cpp", "audio_xtalk_xapo.h", "audio_capture_xapo.cpp", "audio_capture_xapo.h",
    "audio_capture_xapo_test.cpp", "xaudio2_reverb.h", "xaudio2_reverb_test.cpp",
    "d3d_presenter_d3d11.cpp", "d3d_presenter_thread.cpp", "overlay_d3d11.cpp", "overlay_d3d11.h"))}
# The SDL_GPU presenter ships everywhere: Windows builds it as its Vulkan renderer.
POSIX_ONLY = {"build_game.sh", "launcher.sh", "run_game.sh", "docs/building.md", *(f"recomp-runtime/{name}" for name in (
    "audio_output_sdl.cpp", "audio_output_sdl_test.cpp", "audio_matrix_ramp.h", "audio_reverb.cpp", "audio_reverb.h",
    "win32_compat.c", "win32_compat_test.c", "fiber_switch_arm64.S", "fiber_switch_x86_64.S"))}
PLATFORM_FILES = {"windows": WINDOWS_ONLY,
                  "macos": POSIX_ONLY | {"tools/launcher_macos.swift", "tools/launcher-background.jpg"},
                  "linux": POSIX_ONLY | {"build_steamdeck.sh", "install_deps.sh", "tools/launcher_sdl.cpp",
                                         "tools/launcher-background.png"}}
# The Linux ZIP's prebuilt launcher, from tools/build_linux_launcher.sh, so its GAME page builds on a
# machine with no compiler (a stock Steam Deck).
LINUX_LAUNCHER = "launcher-linux-x86_64"
# The PlayStation button glyphs the runtime and every launcher draw, from Kenney's CC0 Input
# Prompts pack. Every ZIP builds one of those, so every ZIP carries them.
GLYPHS = "assets/glyphs/playstation/"
# The build runs only the lifter's Python lift (tools.recomp, which loads tools.disasm and tools.xbe_parser
# and copies its register-model header beside the program).
LIFTER_DIRS = ("tools/recomp/", "tools/disasm/", "tools/xbe_parser/")
LIFTER_FILES = {"LICENSE", "NOTICE", "tools/__init__.py", "templates/runtime/recomp_types.h"}
# extract-xiso.exe and its LICENSE.TXT, copied from the DOA3 test package, and
# dedication-photo.jpg, which run_game.py turns into the staff-roll card.
ARTIFACTS = ROOT / "private" / "release-assets"
# The Windows ZIP carries Python with the build's packages, CMake and llvm-mingw, so players install nothing (#89).
# Each is (URL, SHA-256, the archive folder that ships); the wheels are installed by unpacking them.
PYTHON = ("https://www.nuget.org/api/v2/package/python/3.12.10",
          "0eb85c2dfccccf1b17352de4c397f69194035b7d37149eacc16f1147d93de3b8", "tools/")
WHEELS = [("https://files.pythonhosted.org/packages/70/39/2138d890a8e827636b9de9924fbc8527fe83e38b6d26605b30ac55e30ebe/"
           "capstone-5.0.7-py3-none-win_amd64.whl",
           "4ab8bcb7da8f221ff45926ca168ca33e76f7237d06fbf3c10780002faa2670e1", ""),
          ("https://files.pythonhosted.org/packages/5d/7b/25a221d2c761c6a8ae21bfa3874988ff2583e19cf8a27bf2fee358df7942/"
           "pillow-12.2.0-cp312-cp312-win_amd64.whl",
           "7f84204dee22a783350679a0333981df803dac21a0190d706a50475e361c93f5", ""),
          # truststore lets downloads verify through Windows, which fetches missing roots and trusts proxy roots.
          ("https://files.pythonhosted.org/packages/51/e9/3a7820be2bb0fe53b6bc9c3be26d3d1158004e4c3ab953aa6840b955b1e9/"
           "truststore-0.10.5-py3-none-any.whl",
           "9aaaedaefaf06d8b206278cf8b5012bc897f485a874503501e12d776df78951c", "")]
CMAKE = ("https://github.com/Kitware/CMake/releases/download/v4.4.5/cmake-4.4.5-windows-x86_64.zip",
         "326c826486d46a23cf9d5a1c9ee3a567d427bdd02c4a34071937a2a675cff004", "cmake-4.4.5-windows-x86_64/")
# SDL3's official VC build: Launcher.exe loads SDL3.dll beside itself to name a PlayStation pad's
# buttons. The runner's own copy comes from recomp-runtime/CMakeLists.txt.
SDL3 = ("https://github.com/libsdl-org/SDL/releases/download/release-3.4.16/SDL3-devel-3.4.16-VC.zip",
        "1a784cb2a5c64d56fe7a62090fe9d242d9865f235e4ea9678f1a6ba4e693e7de", "SDL3-3.4.16/")
# ZIP name suffix and README for each platform; macOS and Linux build extract-xiso themselves.
PLATFORMS = {"windows": ("", "docs/test-release.md"),
             "macos": ("-macOS", "docs/test-release-macos.md"),
             "linux": ("-Linux", "docs/test-release-linux.md")}


# The .NET SDK (Roslyn targeting net48) builds the Windows launcher and editor executables.
# Using Roslyn with PE metadata, a manifest and an external backdrop avoids legacy v4.0.30319 csc.exe heuristics
# while keeping tiny EXEs that run on Windows's built-in .NET Framework 4.8 runtime.
DOTNET_REF_PACK_VERSION = "1.0.3"
LAUNCHERS = {
    "Launcher.exe": ("launcher.cs", "", "DOA2U Launcher", "Launcher for Dead or Alive 2 Ultimate native port"),
    "DOA2U.exe": ("launcher.cs", "PLAY_ONLY", "Dead or Alive 2 Ultimate", "Play Dead or Alive 2 Ultimate native port"),
    "VoiceEditor.exe": ("voice_editor.cs", "", "DOA2U Voice Editor", "Voice pack editor for Dead or Alive 2 Ultimate native port"),
}
# JukeboxEditor.exe names the Jukebox's tracks and assigns them, with a preview (tools/jukebox_editor.cs).
JUKEBOX_EDITOR = "JukeboxEditor.exe"
JUKEBOX_EDITOR_SPEC = {
    JUKEBOX_EDITOR: ("jukebox_editor.cs", "", "DOA2U Jukebox Editor", "Jukebox track editor for Dead or Alive 2 Ultimate native port"),
}
APP_MANIFEST = """<?xml version="1.0" encoding="utf-8"?>
<assembly manifestVersion="1.0" xmlns="urn:schemas-microsoft-com:asm.v1">
  <assemblyIdentity version="1.0.0.0" name="DOA2U.Tool" />
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v2">
    <security>
      <requestedPrivileges xmlns="urn:schemas-microsoft-com:asm.v3">
        <requestedExecutionLevel level="asInvoker" uiAccess="false" />
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}" />
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"""
# Optional private icon (fan art from issue #39 holds Tecmo's character and logo art, so it stays untracked).
ICON = ROOT / "private" / "launcher-icon.ico"
# The same art for the macOS and Linux launchers, which load it from the package's private/ folder.
ICON_PNG = ROOT / "private" / "launcher-icon.png"


def _file_version(version):
    """Map a release label (e.g. '0.6.0' or '0.6.1-rc1') to a 4-part PE FileVersion."""
    if not version:
        return "0.0.0.0"
    match = re.match(r"^v?(\d+)(?:\.(\d+))?(?:\.(\d+))?(?:\.(\d+))?", str(version).strip())
    if not match:
        return "0.0.0.0"
    parts = [part or "0" for part in match.groups()]
    return ".".join(parts)


def _dotnet_cmd():
    dotnet = shutil.which("dotnet")
    if not dotnet:
        raise SystemExit("The Windows launchers need the .NET SDK (`dotnet` on PATH)")
    return dotnet


def _build_csharp_tools(out_dir, specs, *, version=None, embed_icon=False, warn_as_error=True):
    """Compile one or more single-file WinForms tools via `dotnet build` targeting net48."""
    dotnet = _dotnet_cmd()
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    file_ver = _file_version(version)
    product_ver = str(version).strip() if version else "0.0.0"
    icon_xml = f"    <ApplicationIcon>{xml_escape(str(ICON))}</ApplicationIcon>\n" if embed_icon and ICON.is_file() else ""
    with tempfile.TemporaryDirectory(prefix="doa2u-dotnet-") as tmp:
        stage = Path(tmp)
        (stage / "app.manifest").write_text(APP_MANIFEST, encoding="utf-8", newline="\n")
        projects = []
        outputs = []
        for exe, (source, define, title, description) in specs.items():
            stem = Path(exe).stem
            proj_dir = stage / stem
            proj_dir.mkdir()
            src_path = ROOT / "tools" / source
            define_xml = f"    <DefineConstants>$(DefineConstants);{xml_escape(define)}</DefineConstants>\n" if define else ""
            warn_xml = "    <TreatWarningsAsErrors>true</TreatWarningsAsErrors>\n" if warn_as_error else ""
            extra_ref = '    <Reference Include="System.Web.Extensions" />\n' if source == "launcher.cs" else ""
            csproj = proj_dir / f"{stem}.csproj"
            csproj.write_text(
                '<Project Sdk="Microsoft.NET.Sdk">\n'
                '  <PropertyGroup>\n'
                '    <OutputType>WinExe</OutputType>\n'
                '    <TargetFramework>net48</TargetFramework>\n'
                f'    <AssemblyName>{xml_escape(stem)}</AssemblyName>\n'
                '    <PlatformTarget>x64</PlatformTarget>\n'
                '    <EnableDefaultCompileItems>false</EnableDefaultCompileItems>\n'
                '    <Deterministic>true</Deterministic>\n'
                '    <DebugType>none</DebugType>\n'
                f'{warn_xml}'
                f'{define_xml}'
                f'{icon_xml}'
                '    <ApplicationManifest>..\\app.manifest</ApplicationManifest>\n'
                '    <Product>Dead or Alive 2 Ultimate Native Port</Product>\n'
                f'    <AssemblyTitle>{xml_escape(title)}</AssemblyTitle>\n'
                f'    <Description>{xml_escape(description)}</Description>\n'
                '    <Company>doa2u-re</Company>\n'
                '    <Copyright>GPL-3.0-or-later</Copyright>\n'
                f'    <Version>{xml_escape(product_ver)}</Version>\n'
                f'    <FileVersion>{xml_escape(file_ver)}</FileVersion>\n'
                f'    <AssemblyVersion>{xml_escape(file_ver)}</AssemblyVersion>\n'
                '  </PropertyGroup>\n'
                '  <ItemGroup>\n'
                f'    <Compile Include="{xml_escape(str(src_path))}" />\n'
                f'    <PackageReference Include="Microsoft.NETFramework.ReferenceAssemblies.net48" Version="{DOTNET_REF_PACK_VERSION}" PrivateAssets="all" />\n'
                '    <Reference Include="System.Drawing" />\n'
                f'{extra_ref}'
                '    <Reference Include="System.Windows.Forms" />\n'
                '  </ItemGroup>\n'
                '</Project>\n',
                encoding="utf-8",
                newline="\n",
            )
            projects.append(csproj)
            outputs.append((proj_dir / "bin" / "Release" / "net48" / exe, out_dir / exe))

        if len(projects) == 1:
            target = projects[0]
        else:
            target = stage / "build.proj"
            items = "\n".join(f'    <ProjectFile Include="{xml_escape(str(p))}" />' for p in projects)
            target.write_text(
                '<Project DefaultTargets="Build">\n'
                '  <ItemGroup>\n'
                f'{items}\n'
                '  </ItemGroup>\n'
                '  <Target Name="Restore">\n'
                '    <MSBuild Projects="@(ProjectFile)" Targets="Restore" BuildInParallel="true" />\n'
                '  </Target>\n'
                '  <Target Name="Build" DependsOnTargets="Restore">\n'
                '    <MSBuild Projects="@(ProjectFile)" Targets="Build" Properties="Configuration=Release" BuildInParallel="true" />\n'
                '  </Target>\n'
                '</Project>\n',
                encoding="utf-8",
                newline="\n",
            )
        env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
        cmd = [dotnet, "build", str(target), "-c", "Release", "-nologo", "-v", "minimal"]
        if len(projects) > 1:
            cmd.append("--no-restore")
        subprocess.run(cmd, env=env, check=True)
        for built, dest in outputs:
            shutil.copy2(built, dest)


def build_launchers(out_dir, version=None):
    """Launcher.exe (build, settings, play), DOA2U.exe (play) and VoiceEditor.exe into out_dir."""
    _build_csharp_tools(out_dir, LAUNCHERS, version=version, embed_icon=True, warn_as_error=True)


def build_jukebox_editor(out_dir, version=None):
    _build_csharp_tools(out_dir, JUKEBOX_EDITOR_SPEC, version=version, embed_icon=False, warn_as_error=False)


def git(*args, cwd=ROOT):
    return subprocess.check_output(["git", *args], cwd=cwd)


def download(url, digest):
    """A pinned upstream ZIP, downloaded once into ARTIFACTS."""
    cached = ARTIFACTS / "downloads" / digest
    if not cached.is_file() or sha256(cached) != digest:
        cached.parent.mkdir(parents=True, exist_ok=True)
        cached.unlink(missing_ok=True)
        fetch_verified(url, digest, cached, url.rsplit("/", 1)[1])
    return cached


def bundle(package, prefix, url, digest, top, skip=()):
    """Copy a pinned upstream ZIP's folder top, minus paths starting with skip, into the package at prefix."""
    with zipfile.ZipFile(download(url, digest)) as source:
        for info in source.infolist():
            path = info.filename[len(top):]
            if info.filename.startswith(top) and not info.is_dir() and not path.startswith(skip):
                package.writestr(prefix + path, source.read(info))


def bundle_file(package, prefix, url, digest, top, member):
    """Copy one file of a pinned upstream ZIP into the package at prefix, under its own name."""
    with zipfile.ZipFile(download(url, digest)) as source:
        package.writestr(prefix + member.rsplit("/", 1)[-1], source.read(top + member))


def write_identity(package, name, version):
    """VERSION, which tools/update.py compares with the newest release, and NETPLAY, the tree IDs netplay pairs on."""
    package.writestr(f"{name}/VERSION", version)
    trees = git("rev-parse", *(f"HEAD:{tree}" for tree in NETPLAY_TREES)).decode().split()
    package.writestr(f"{name}/NETPLAY", " ".join(trees))


def shipped(path, platform):
    """Whether a repository file belongs in the platform's release."""
    # Players' texture packs and dumps sit beside the launcher; a release never carries them.
    if path.startswith("textures/"):
        return False
    # The runtime and both launchers load these from beside the launcher at run time.
    if path.startswith(GLYPHS):
        return True
    if path in PLATFORM_FILES[platform]:
        return True
    if any(path in files for files in PLATFORM_FILES.values()):
        return False
    return path not in DEV_FILES and not path.startswith(DEV_PREFIXES)


def lifter_shipped(path):
    """Whether a lifter file belongs in a release: its licenses and the lift's sources, without tests or notes."""
    if path in LIFTER_FILES or path.startswith("LICENSES/"):
        return True
    name = path.rsplit("/", 1)[-1]
    return path.startswith(LIFTER_DIRS) and not name.startswith("test_") and not name.endswith(".md")


def executable(path):
    """A ZIP entry for path with Unix mode 0755; ZipFile.write on Windows would drop the executable bit."""
    info = zipfile.ZipInfo(path, time.localtime()[:6])
    info.compress_type = zipfile.ZIP_DEFLATED
    info.create_system = 3  # Unix, or unzip ignores the mode below
    info.external_attr = 0o100755 << 16
    return info


def archive(cwd, prefix, keep):
    with tarfile.open(fileobj=io.BytesIO(git("archive", "--format=tar", "HEAD", cwd=cwd))) as tar:
        for member in tar.getmembers():
            if member.isfile() and keep(member.name):
                # Keep Git's file mode so the shell scripts stay executable after unzipping.
                info = zipfile.ZipInfo(prefix + member.name, time.localtime()[:6])
                info.compress_type = zipfile.ZIP_DEFLATED
                info.create_system = 3  # Unix, or unzip ignores the mode below
                info.external_attr = (0o100000 | member.mode) << 16
                yield info, tar.extractfile(member).read()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version", nargs="?")
    parser.add_argument("--platform", choices=PLATFORMS, default="windows")
    parser.add_argument("--launchers", type=Path, metavar="DIR",
                        help="only build Launcher.exe, DOA2U.exe and VoiceEditor.exe into DIR (the repository root for a checkout)")
    args = parser.parse_args()
    if args.launchers:
        build_launchers(args.launchers)
        build_jukebox_editor(Path(args.launchers))
        return
    if not args.version:
        parser.error("give a version, or --launchers DIR")
    suffix, readme = PLATFORMS[args.platform]
    # v0.2.1 and v0.2.2 shipped icon-less exes from a tree without it, and updating stripped installed icons.
    icon = ICON if args.platform == "windows" else ICON_PNG
    if not icon.is_file():
        raise SystemExit(f"Missing {icon}: the release launchers would ship without their icon")
    if git("status", "--porcelain", "--untracked-files=no").strip():
        raise SystemExit("Commit first: the package is built from HEAD")
    pinned = git("ls-tree", "HEAD", SUBMODULE).split()[2].decode()
    if git("rev-parse", "HEAD", cwd=ROOT / SUBMODULE).decode().strip() != pinned or \
            git("status", "--porcelain", cwd=ROOT / SUBMODULE).strip():
        raise SystemExit(f"{SUBMODULE} must be a clean checkout of {pinned}")

    name = f"DOA2U-{args.version}"
    out = ROOT / "private" / "release" / f"{name}{suffix}.zip"
    if out.exists():
        raise SystemExit(f"{out} already exists")
    windows = args.platform == "windows"
    artifacts = ("extract-xiso.exe", "LICENSE.TXT", "dedication-photo.jpg")
    linux = args.platform == "linux"
    missing = [a for a in artifacts + ((LINUX_LAUNCHER,) if linux else ()) if not (ARTIFACTS / a).is_file()]
    if missing:
        raise SystemExit(f"Missing from {ARTIFACTS}: {', '.join(missing)}")
    out.parent.mkdir(parents=True, exist_ok=True)
    partial = out.with_suffix(".zip.tmp")
    with zipfile.ZipFile(partial, "w", zipfile.ZIP_DEFLATED) as package:
        for path, data in archive(ROOT, f"{name}/", lambda path: shipped(path, args.platform)):
            package.writestr(path, data)
        lifter_prefix = f"{name}/{SUBMODULE}/"
        lifter = set()
        for path, data in archive(ROOT / SUBMODULE, lifter_prefix, lifter_shipped):
            package.writestr(path, data)
            lifter.add(path.filename[len(lifter_prefix):])
        # A pin that moves part of the lift must not ship a ZIP that cannot build.
        missing = sorted(LIFTER_FILES - lifter) + [d for d in LIFTER_DIRS if not any(p.startswith(d) for p in lifter)]
        if missing:
            raise SystemExit(f"{SUBMODULE} at its pin lacks {', '.join(missing)}; update the lifter lists")
        if windows:
            for artifact in artifacts[:2]:
                package.write(ARTIFACTS / artifact, f"{name}/tools/artifacts/{artifact}")
            bundle(package, f"{name}/tools/python/", *PYTHON)
            for wheel in WHEELS:
                bundle(package, f"{name}/tools/python/Lib/site-packages/", *wheel)
            # The build never runs the GUI or reads the manuals; leaving them out saves 11 MB.
            bundle(package, f"{name}/tools/cmake/", *CMAKE, skip=("bin/cmake-gui.exe", "doc/cmake/html/", "man/"))
            bundle(package, f"{name}/{NINJA.as_posix()}/", NINJA_URL, NINJA_SHA256, "")
            package.write(ROOT / "recomp-runtime/licenses/SPIRV-Cross.txt", f"{name}/{NINJA.as_posix()}/COPYING")
            # The build targets x86-64 only and never runs LLDB; leaving out other sysroots and LLDB's Python saves 257 MB.
            bundle(package, f"{name}/{LLVM_MINGW.as_posix()}/", LLVM_MINGW_URL, LLVM_MINGW_SHA256,
                   LLVM_MINGW_URL.rsplit("/", 1)[1].removesuffix(".zip") + "/",
                   skip=("aarch64-w64-mingw32/", "armv7-w64-mingw32/", "i686-w64-mingw32/", "python/"))
            with tempfile.TemporaryDirectory() as launchers:
                build_launchers(Path(launchers), version=args.version)
                build_jukebox_editor(Path(launchers), version=args.version)
                for exe in (*LAUNCHERS, JUKEBOX_EDITOR):
                    package.write(Path(launchers) / exe, f"{name}/{exe}")
            # Launcher.exe reads a PlayStation pad's type through SDL3.dll beside itself; the build's runner
            # is copied its own SDL3.dll by recomp-runtime/CMakeLists.txt.
            bundle_file(package, f"{name}/", *SDL3, "lib/x64/SDL3.dll")
        if linux:
            package.writestr(executable(f"{name}/tools/artifacts/{LINUX_LAUNCHER}"), (ARTIFACTS / LINUX_LAUNCHER).read_bytes())
        package.write(ARTIFACTS / artifacts[2], f"{name}/private/{artifacts[2]}")
        if not windows:
            package.write(ICON_PNG, f"{name}/private/launcher-icon.png")
        package.write(ROOT / readme, f"{name}/README.txt")
        write_identity(package, name, args.version)
    partial.rename(out)
    # Upload beside the ZIP: tools/update.py checks it against GitHub's digest, then trusts its digests and modes
    # over the ranged ZIP's directory.
    manifest = out.with_name(out.name + ".sha256.json")
    with zipfile.ZipFile(out) as package:
        manifest.write_text(json.dumps({info.filename: [hashlib.sha256(package.read(info)).hexdigest(),
                                                        (info.external_attr >> 16) & 0o777]
                                        for info in package.infolist() if not info.is_dir()}, indent=0), encoding="utf-8")
    print(out)
    print(manifest)


if __name__ == "__main__":
    main()
