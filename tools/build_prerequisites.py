# SPDX-License-Identifier: GPL-3.0-or-later
"""Find the pinned llvm-mingw compiler, ffmpeg on Windows and, on x86-64 Linux, extract-xiso,
downloading each when missing."""
# Adapted from committed DOAXBV tools/build_prerequisites.py at 5761e89.
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import shutil
import ssl
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
import zipfile

from extract_iso import find_on_path, sha256

LLVM_MINGW_URL = ("https://github.com/mstorsjo/llvm-mingw/releases/download/20261006/"
                  "llvm-mingw-20261006-ucrt-x86_64.zip")
LLVM_MINGW_SHA256 = "317492c456aa27ee607a5919f1d2d38dcdc1112516a24d0bf4b00d078f52d17a"
LLVM_MINGW = Path("tools/llvm-mingw")
# Upstream's Linux binary is x86-64 and needs glibc 2.34 or newer.
# shortcut: macOS is not fetched because upstream's binary is arm64 only; add it if one covers Intel Macs.
EXTRACT_XISO_URL = ("https://github.com/XboxDev/extract-xiso/releases/download/build-202609111233/"
                    "extract-xiso_Linux.zip")
EXTRACT_XISO_SHA256 = "c4b9fbf86b57c74d07fb643522740ae82034d8280ccde24528752cd1cb0b798d"


# ffmpeg decodes DOA4's XMA audio for tools/import_doa4_voices.py and tools/import_soundtrack.py.
# Gyan Doshi's essentials build (GPL, as this project; static, with the xma1 decoder), mirrored on GitHub.
FFMPEG_URL = ("https://github.com/GyanD/codexffmpeg/releases/download/9.0.2/"
              "ffmpeg-9.0.2-essentials_build.zip")
FFMPEG_SHA256 = "60f467265b1e312373dbcd92200c2618a74850f98d3d078e94296bb3fa2047ba"
FFMPEG = Path("tools/ffmpeg")

# Ninja replaces recursive MinGW Makefiles on Windows; single ~600 KB binary (Apache-2.0).
NINJA_URL = "https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip"
NINJA_SHA256 = "07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65"
NINJA = Path("tools/ninja")

# CMake downloads (recomp-runtime/CMakeLists.txt): pre-fetched concurrently so
# cold configure skips sequential network waits. CMake verifies the same hashes itself.
CMAKE_COMMON_DOWNLOADS = (
    ("smaa.tar.gz",
     "https://codeload.github.com/iryoku/smaa/tar.gz/71c806a838bdd7d517df19192a20f0c61b3ca29d",
     "046a435f5713f8bfe8148fe6305c2abf1409fc2122bee6070061c675e1e55f57"),
    ("imgui-1.91.9.tar.gz",
     "https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9.tar.gz",
     "3872a5f90df78fced023c1945f4466b654fd74573370b77b17742149763a7a7c"),
    ("opus-1.6.1.tar.gz",
     "https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz",
     "6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1"),
    ("xbrz/xbrz.cpp",
     "https://raw.githubusercontent.com/hrydgard/ppsspp/9f286ee4ca1093ba7ad3541d9c66b68fbeda0f23/ext/xbrz/xbrz.cpp",
     "35283301d48ff518c8394c674195d086325697a51bf4d72213e636f1df213c7e"),
    ("xbrz/config.h",
     "https://raw.githubusercontent.com/hrydgard/ppsspp/9f286ee4ca1093ba7ad3541d9c66b68fbeda0f23/ext/xbrz/config.h",
     "bbb7d3ab1c25851673a71c126188cc1f02dc483819f04af8a8241dac71e9fe1a"),
    ("xbrz_upstream.h",
     "https://raw.githubusercontent.com/hrydgard/ppsspp/9f286ee4ca1093ba7ad3541d9c66b68fbeda0f23/ext/xbrz/xbrz.h",
     "f0c59293edf8268abe7e749f017fe84c9ae38303aef2afc3244b2fdba9aeb69c"),
    ("pl_mpeg_upstream.h",
     "https://raw.githubusercontent.com/phoboslab/pl_mpeg/c871f2be022ece7ef4f64230b4fb8e1fb9eb6023/pl_mpeg.h",
     "3a8cb30c83c2a1147719c30fe0c8b93da2987aa43140077c575b39aaa75fc2c9"),
)
CMAKE_WINDOWS_DOWNLOADS = (
    ("SDL3-devel-3.4.16-VC.zip",
     "https://github.com/libsdl-org/SDL/releases/download/release-3.4.16/SDL3-devel-3.4.16-VC.zip",
     "1a784cb2a5c64d56fe7a62090fe9d242d9865f235e4ea9678f1a6ba4e693e7de"),
    ("lwjgl-shaderc-3.4.3-natives-windows.jar",
     "https://repo1.maven.org/maven2/org/lwjgl/lwjgl-shaderc/3.4.3/lwjgl-shaderc-3.4.3-natives-windows.jar",
     "e8e631d007b36edf1440cb4d42654a9b5c03bcb91b9c333c6a81ec6a3911f8bc"),
    ("sdl_shadercross.tar.gz",
     "https://codeload.github.com/libsdl-org/SDL_shadercross/tar.gz/1ff05bec573988a98ef9e0260b4da44f512b8367",
     "60aae35ff71bd1d5f85b363e9d077a86bb27dd36333c42685e56c2fd541174d2"),
    ("spirv_cross.tar.gz",
     "https://codeload.github.com/KhronosGroup/SPIRV-Cross/tar.gz/1a6169566c73d3da552748fc372fe2bbb856e46e",
     "0f295b214b164e42a1d21537c8da7b44569806c16220dda9798558edfaacd11e"),
    ("dxc_2026_02_20.zip",
     "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2602/dxc_2026_02_20.zip",
     "a1e89031421cf3c1fca6627766ab3020ca4f962ac7e2caa7fab2b33a8436151e"),
)
CMAKE_LINUX_SDL3_DOWNLOAD = (
    ("SDL3-3.4.12.tar.gz",
     "https://github.com/libsdl-org/SDL/releases/download/release-3.4.12/SDL3-3.4.12.tar.gz",
     "f07b958a9ac5020fb7a44cadb957f658b2149c3c8abb4f63145fac9303249db7"),
)
# Trimmed SDL3 build options shared with recomp-runtime/CMakeLists.txt for the
# persistent Linux/Steam Deck SDL3 prefix (~/.cache/doa2u-re/sdl3-3.4.12-*).
LINUX_SDL3_CMAKE_ARGS = (
    "-DSDL_SHARED=ON",
    "-DSDL_STATIC=OFF",
    "-DSDL_INSTALL=ON",
    "-DSDL_TEST_LIBRARY=OFF",
    "-DSDL_TESTS=OFF",
    "-DSDL_EXAMPLES=OFF",
    "-DSDL_CAMERA=OFF",
    "-DSDL_SENSOR=OFF",
    "-DSDL_TRAY=OFF",
    "-DSDL_JACK=OFF",
    "-DSDL_SNDIO=OFF",
    "-DSDL_OSS=OFF",
    "-DSDL_DISKAUDIO=OFF",
    "-DSDL_KMSDRM=OFF",
    "-DSDL_OPENVR=OFF",
    "-DSDL_VIVANTE=OFF",
    "-DSDL_ROCKCHIP=OFF",
    "-DSDL_RPI=OFF",
)
CMAKE_DOWNLOADS = CMAKE_WINDOWS_DOWNLOADS + CMAKE_COMMON_DOWNLOADS


def runs_upstream_linux_binary():
    """True on x86-64 Linux with glibc 2.34 or newer, which upstream's Linux binary needs."""
    if not sys.platform.startswith("linux") or platform.machine() not in ("x86_64", "AMD64"):
        return False
    libc, version = platform.libc_ver()
    try:
        return libc == "glibc" and tuple(map(int, version.split(".")[:2])) >= (2, 34)
    except ValueError:
        return False


def fetch_verified(url, expected_sha256, archive, name, manual=""):
    try:
        import truststore  # the Windows release bundles it; elsewhere Python's own CA store is used
        truststore.inject_into_ssl()
    except ImportError:
        pass
    try:
        with urllib.request.urlopen(url, timeout=60) as response, archive.open("xb") as file:
            shutil.copyfileobj(response, file)
    except (OSError, urllib.error.URLError) as error:
        message = f"Could not download {name}: {error}. Retry when online."
        if isinstance(getattr(error, "reason", error), ssl.SSLCertVerificationError):
            # Antivirus HTTPS scanning, a VPN or a proxy usually re-signs the connection with a root Python lacks.
            message += (f" If antivirus HTTPS scanning, a VPN or a proxy is on, pause it and rerun, or download "
                        f"{url} in your browser. {manual}").rstrip()
        raise ValueError(message) from error
    if sha256(archive) != expected_sha256:
        raise ValueError(f"The {name} download failed its SHA-256 check. Rerun the build.")


def install_llvm_mingw(root):
    target = root / LLVM_MINGW
    if target.exists():
        raise ValueError(f"{target} exists but has no bin/clang.exe. Delete it and rerun the build.")
    private = root / "private"
    private.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="llvm-mingw-", dir=private) as folder:
        archive = Path(folder) / "llvm-mingw.zip"
        print("Downloading the llvm-mingw compiler (190 MB)...", flush=True)
        fetch_verified(LLVM_MINGW_URL, LLVM_MINGW_SHA256, archive, "llvm-mingw",
                       f"Extract the folder inside it into {target} so {target / 'bin/clang.exe'} exists.")
        print("Extracting llvm-mingw...", flush=True)
        staging = Path(folder) / "extract"
        with zipfile.ZipFile(archive) as contents:
            contents.extractall(staging)
        (top,) = staging.iterdir()  # the release ZIP holds one versioned folder
        target.parent.mkdir(parents=True, exist_ok=True)
        # Antivirus scans of the fresh executables can briefly lock the folder against renaming.
        for attempt in range(30):
            try:
                top.replace(target)
                break
            except PermissionError:
                if attempt == 29:
                    raise
                time.sleep(1)


def llvm_mingw(root):
    """Return clang.exe (pinned copy, else a llvm-mingw on PATH) and put its folder, which also holds mingw32-make, first on PATH."""
    clang = root / LLVM_MINGW / "bin/clang.exe"
    if not clang.is_file():
        # shortcut: a PATH toolchain skips the pin and SHA-256 check; it must ship mingw32-make like llvm-mingw does.
        found = find_on_path("clang.exe") if sys.platform == "win32" else None
        if found and (Path(found).parent / "mingw32-make.exe").is_file():
            clang = Path(found)
    if not clang.is_file():
        install_llvm_mingw(root)
        if not clang.is_file():
            raise ValueError(f"llvm-mingw was extracted, but {clang} is missing; extract {LLVM_MINGW_URL} there.")
    path = os.environ.get("PATH", "").split(os.pathsep)
    os.environ["PATH"] = os.pathsep.join([str(clang.parent)] + [p for p in path if p != str(clang.parent)])
    return clang


def extract_xiso(root):
    """Return the extract-xiso to run: the one on PATH, else on x86-64 glibc Linux the pinned upstream build."""
    if find_on_path("extract-xiso") or not runs_upstream_linux_binary():
        return "extract-xiso"
    # Keyed by the pin, so a new pin downloads a new binary.
    tool = root / f"private/extract-xiso-{EXTRACT_XISO_SHA256[:12]}"
    if not tool.is_file():
        (root / "private").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="extract-xiso-", dir=root / "private") as folder:
            archive, staged = Path(folder) / "extract-xiso.zip", Path(folder) / "extract-xiso"
            print("Downloading extract-xiso...", flush=True)
            fetch_verified(EXTRACT_XISO_URL, EXTRACT_XISO_SHA256, archive, "extract-xiso")
            with zipfile.ZipFile(archive) as contents:
                staged.write_bytes(contents.read("extract-xiso"))
            staged.chmod(0o755)
            staged.replace(tool)
    return tool


def find_ffmpeg(root):
    """The ffmpeg the build fetched (tools/ffmpeg), else the one on PATH, else None."""
    bundled = Path(root) / FFMPEG / "ffmpeg.exe"
    if bundled.is_file():
        return str(bundled)
    # Only absolute PATH entries: a relative one resolves against the working directory, and on
    # Windows shutil.which prepends that directory itself, so a planted ffmpeg.exe there would be
    # found and run. Nothing this starts may come from where the tool happened to be run.
    path = [entry for entry in os.environ.get("PATH", "").split(os.pathsep) if os.path.isabs(entry)]
    found = shutil.which("ffmpeg", path=os.pathsep.join(path))
    if found is None:
        return None
    if os.path.normcase(os.path.dirname(os.path.abspath(found))) == os.path.normcase(os.path.abspath(os.curdir)):
        return None  # shutil.which found it there, not on PATH
    return found


def ffmpeg(root):
    """On Windows, fetch the pinned ffmpeg into tools/ffmpeg once (ffmpeg.exe and its licence); return find_ffmpeg."""
    target = Path(root) / FFMPEG
    if sys.platform == "win32" and not (target / "ffmpeg.exe").is_file():
        if target.exists():
            raise ValueError(f"{target} exists but has no ffmpeg.exe. Delete it and rerun.")
        (Path(root) / "private").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="ffmpeg-", dir=Path(root) / "private") as folder:
            archive = Path(folder) / "ffmpeg.zip"
            print("Downloading ffmpeg for DOA4's audio (115 MB)...", flush=True)
            fetch_verified(FFMPEG_URL, FFMPEG_SHA256, archive, "ffmpeg")
            staging = Path(folder) / "ffmpeg"
            staging.mkdir()
            with zipfile.ZipFile(archive) as contents:
                for name in contents.namelist():
                    if name.endswith(("/bin/ffmpeg.exe", "/LICENSE", "/README.txt")):
                        (staging / name.rsplit("/", 1)[1]).write_bytes(contents.read(name))
            if not (staging / "ffmpeg.exe").is_file():
                raise ValueError(f"{FFMPEG_URL} holds no bin/ffmpeg.exe")
            target.parent.mkdir(parents=True, exist_ok=True)
            for attempt in range(30):
                try:
                    staging.replace(target)
                    break
                except PermissionError:
                    if attempt == 29:
                        raise
                    time.sleep(1)
    found = find_ffmpeg(root)
    if found is None:
        # Never the bare name "ffmpeg": a subprocess would resolve it against the working
        # directory on Windows and run whatever file sits there.
        raise FileNotFoundError("ffmpeg was not found: none is bundled in tools/ffmpeg and none is on PATH.")
    return found


def ninja(root):
    """Return ninja.exe on Windows (bundled/fetched in tools/ninja, else on PATH)."""
    root = Path(root)
    tool = root / NINJA / "ninja.exe"
    if not tool.is_file():
        found = find_on_path("ninja.exe") if sys.platform == "win32" else None
        if found:
            tool = Path(found)
    if not tool.is_file():
        target = root / NINJA
        if target.exists():
            raise ValueError(f"{target} exists but has no ninja.exe. Delete it and rerun the build.")
        (root / "private").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="ninja-", dir=root / "private") as folder:
            archive = Path(folder) / "ninja-win.zip"
            print("Downloading Ninja...", flush=True)
            fetch_verified(NINJA_URL, NINJA_SHA256, archive, "ninja")
            staging = Path(folder) / "ninja"
            staging.mkdir()
            with zipfile.ZipFile(archive) as contents:
                (staging / "ninja.exe").write_bytes(contents.read("ninja.exe"))
            target.parent.mkdir(parents=True, exist_ok=True)
            for attempt in range(30):
                try:
                    staging.replace(target)
                    break
                except PermissionError:
                    if attempt == 29:
                        raise
                    time.sleep(1)
    return tool


def _has_system_sdl3():
    return any(Path(folder).is_dir() for folder in (
        "/usr/lib/cmake/SDL3",
        "/usr/lib64/cmake/SDL3",
        "/usr/lib/x86_64-linux-gnu/cmake/SDL3",
        "/usr/lib/aarch64-linux-gnu/cmake/SDL3",
        "/usr/local/lib/cmake/SDL3",
    ))


def linux_sdl3_cache_dir(cache_root=None):
    """Per-user persistent SDL3 install prefix on Linux/Steam Deck (shared across release ZIPs)."""
    base = Path(cache_root) if cache_root is not None else Path(
        os.environ.get("XDG_CACHE_HOME") or (Path.home() / ".cache")
    )
    return base / "doa2u-re" / f"sdl3-3.4.12-linux-{platform.machine() or 'x86_64'}"


def _linux_sdl3_stamp():
    _, _, digest = CMAKE_LINUX_SDL3_DOWNLOAD[0]
    return f"{digest}:{','.join(LINUX_SDL3_CMAKE_ARGS)}\n"


def _find_cached_sdl3_cmake_dir(prefix):
    stamp = prefix / ".doa2u-sdl3-ready"
    try:
        if stamp.read_text(encoding="utf-8") != _linux_sdl3_stamp():
            return None
    except OSError:
        return None
    for libdir in ("lib", "lib64", f"lib/{platform.machine()}-linux-gnu"):
        cmake_dir = prefix / libdir / "cmake" / "SDL3"
        if (cmake_dir / "SDL3Config.cmake").is_file():
            return cmake_dir
    return None


def ensure_linux_sdl3_cache(build_dir, compilers=None, jobs=None, cache_root=None):
    """Return a cached Linux SDL3 CMake dir, building it once into ~/.cache/doa2u-re when absent.

    Returns None if a system SDL3 package exists or if the cache build cannot complete
    (the caller falls back to CMake's RECOMP_FETCH_SDL3).
    """
    if _has_system_sdl3():
        return None
    prefix = linux_sdl3_cache_dir(cache_root)
    cached = _find_cached_sdl3_cmake_dir(prefix)
    if cached is not None:
        return cached
    cmake_exe = shutil.which("cmake")
    ninja_exe = shutil.which("ninja")
    if not (cmake_exe and ninja_exe):
        return None
    rel, url, digest = CMAKE_LINUX_SDL3_DOWNLOAD[0]
    archive = Path(build_dir) / rel
    prefix.parent.mkdir(parents=True, exist_ok=True)
    staging = prefix.with_name(f"{prefix.name}.tmp-{os.getpid()}")
    shutil.rmtree(staging, ignore_errors=True)
    try:
        with tempfile.TemporaryDirectory(prefix="doa2u-sdl3-", dir=prefix.parent) as work:
            work_path = Path(work)
            tarball = archive if (archive.is_file() and sha256(archive) == digest) else (work_path / rel)
            if tarball != archive:
                fetch_verified(url, digest, tarball, rel)
            src_root = work_path / "src"
            src_root.mkdir()
            with tarfile.open(tarball, "r:gz") as tf:
                tf.extractall(src_root, filter="data")
            src_dir = src_root / "SDL3-3.4.12"
            if not (src_dir / "CMakeLists.txt").is_file():
                return None
            sdl_build = work_path / "build"
            cfg = [cmake_exe, "-S", str(src_dir), "-B", str(sdl_build), "-G", "Ninja",
                   "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_INSTALL_PREFIX={staging}",
                   *LINUX_SDL3_CMAKE_ARGS]
            if compilers:
                cfg += [f"-DCMAKE_C_COMPILER={compilers[0]}", f"-DCMAKE_CXX_COMPILER={compilers[1]}"]
            build_jobs = str(max(1, int(jobs or max(2, (os.cpu_count() or 4) // 2))))
            subprocess.run(cfg, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run([cmake_exe, "--build", str(sdl_build), "--parallel", build_jobs],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run([cmake_exe, "--install", str(sdl_build)],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            (staging / ".doa2u-sdl3-ready").write_text(_linux_sdl3_stamp(), encoding="utf-8")
            if prefix.exists():
                if _find_cached_sdl3_cmake_dir(prefix) is not None:
                    shutil.rmtree(staging, ignore_errors=True)
                    return _find_cached_sdl3_cmake_dir(prefix)
                shutil.rmtree(prefix, ignore_errors=True)
            os.replace(staging, prefix)
            return _find_cached_sdl3_cmake_dir(prefix)
    except (OSError, ValueError, tarfile.TarError, subprocess.CalledProcessError):
        shutil.rmtree(staging, ignore_errors=True)
        return None


def prefetch_cmake_downloads(build_dir, platform_name=None):
    """Download missing CMake archives concurrently into build_dir.

    Best-effort: CMake's own file(DOWNLOAD) verifies the same hashes and retries any miss.
    """
    build_dir = Path(build_dir)
    target = sys.platform if platform_name is None else platform_name
    if target == "win32":
        entries = CMAKE_DOWNLOADS
    elif target.startswith("linux"):
        need_sdl3 = not _has_system_sdl3() and _find_cached_sdl3_cmake_dir(linux_sdl3_cache_dir()) is None
        entries = (CMAKE_LINUX_SDL3_DOWNLOAD if need_sdl3 else ()) + CMAKE_COMMON_DOWNLOADS
    else:
        entries = CMAKE_COMMON_DOWNLOADS
    missing = []
    for rel, url, digest in entries:
        dest = build_dir / rel
        if not (dest.is_file() and sha256(dest) == digest):
            missing.append((dest, url, digest))
    if not missing:
        return

    def fetch_one(item):
        dest, url, digest = item
        dest.parent.mkdir(parents=True, exist_ok=True)
        partial = dest.with_name(dest.name + f".part-{os.getpid()}")
        partial.unlink(missing_ok=True)
        try:
            fetch_verified(url, digest, partial, dest.name)
            os.replace(partial, dest)
        except (OSError, ValueError):
            partial.unlink(missing_ok=True)

    with ThreadPoolExecutor(max_workers=min(6, len(missing))) as pool:
        list(pool.map(fetch_one, missing))
