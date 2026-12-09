# SPDX-License-Identifier: GPL-3.0-or-later
"""Lift the privately selected game executable and build its native runner."""
import argparse
import contextlib
from concurrent.futures import ThreadPoolExecutor
import errno
import hashlib
import importlib.util
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time
import uuid

from extract_iso import extract, run_logged, sha256
from build_prerequisites import ensure_linux_sdl3_cache, extract_xiso, ffmpeg, llvm_mingw, ninja, prefetch_cmake_downloads

ROOT = Path(__file__).resolve().parents[1]
LIFTER = ROOT / "tools/xboxrecomp"
XBE_SHA256 = "30d5bd3ff363afb72ea4d5058537013e284df0930f1921d345aeaf44af288a0c"
CAPSTONE = "5.0.7"
PILLOW = "12.2.0"  # minimum; run_game.py builds the optional dedication card with it
# The generated program the runtime was validated against. Changing the lifter
# pin or the function list in tools/doa2u/functions changes it; regenerate and update both.
PROGRAM_SHA256 = "6d0ca72586b794644fbdf865b67f75ccef5801d2ebed6fbdc696a00bea6c3b27"
PROGRAM_EBP = 0
PROGRAM_SPLIT = 250
# The disassembler's function list, minus call edges the lift does not need, so players skip disassembly.
FUNCTIONS = ROOT / "tools/doa2u/functions"
# Seconds and output lines each step took in the validated build; they pace the progress bar.
# The build starts every generated file at once, so the compile advances by time alone.
STEPS = {"xbe-parser": (5, 253), "disasm": (1440, 33), "lift": (60, 0),
         "configure": (20, 20), "build": (65, 0)}
LABELS = {"xbe-parser": "Reading the executable", "disasm": "Disassembling",
          "lift": "Translating to C", "configure": "Configuring", "build": "Compiling"}


def build_fraction(plan, finished, lines, elapsed):
    """Share of the planned steps done: finished ones plus the current one's output or time."""
    total = sum(STEPS[step][0] for step in plan)
    done = sum(STEPS[step][0] for step in plan[:finished])
    if finished < len(plan):
        seconds, expected = STEPS[plan[finished]]
        # Time alone stops short of the step's end, so a slower PC waits on real output.
        share = min(elapsed / seconds, 0.95)
        done += seconds * min(max(lines / expected, share) if expected else share, 0.99)
    return done / total


def failure_excerpt(lines, size=20):
    """The log's end, led by the first error when it lies earlier: CMake prints its cause before a long help."""
    end = max(len(lines) - size, 0)
    first = next((i for i, line in enumerate(lines[:end]) if "error" in line.lower()), None)
    if first is None:
        return lines[end:]
    if first + size >= end:
        return lines[first:]
    return [*lines[first:first + size], "...", *lines[end:]]


class Progress:
    """One console bar across the build steps; each step's output still goes to its log."""

    def __init__(self, plan):
        self.plan, self.finished, self.lines = plan, 0, 0
        self.start = self.step_start = time.monotonic()

    def draw(self):
        now = time.monotonic()
        share = build_fraction(self.plan, self.finished, self.lines, now - self.step_start)
        label = LABELS[self.plan[min(self.finished, len(self.plan) - 1)]]
        minutes, seconds = divmod(int(now - self.start), 60)
        print(f"\r[{'#' * int(share * 30):<30}] {share:4.0%}  {label:<22} {minutes:02d}:{seconds:02d} elapsed",
              end="", flush=True)

    def count_line(self):
        self.lines += 1

    def tick(self, stop):
        while not stop.wait(1):
            self.draw()

    def run(self, args, log_path, cwd=None):
        if sys.stdout.isatty():
            self.run_with_bar(args, log_path, cwd)
        else:
            run_logged(args, log_path, cwd)
            self.finished += 1

    def run_with_bar(self, args, log_path, cwd):
        stop = threading.Event()
        ticker = threading.Thread(target=self.tick, args=(stop,), daemon=True)
        self.draw()
        ticker.start()
        try:
            run_logged(args, log_path, cwd, on_line=self.count_line)
        except subprocess.CalledProcessError:
            stop.set()
            ticker.join()
            excerpt = failure_excerpt(log_path.read_text(encoding="utf-8", errors="replace").splitlines())
            print(f"\n{LABELS[self.plan[self.finished]]} failed. Excerpt of {log_path}:", *excerpt, sep="\n")
            raise
        finally:
            stop.set()
            ticker.join()
        self.finished, self.lines, self.step_start = self.finished + 1, 0, time.monotonic()
        self.draw()
        if self.finished == len(self.plan):
            print()


def selected_xbe():
    target = json.loads((ROOT / "private/target.json").read_text(encoding="utf-8"))
    xbe = (ROOT / target["xbe_path"]).resolve(strict=True)
    if not xbe.is_relative_to((ROOT / "private").resolve()) or not xbe.is_file():
        raise ValueError("Selected executable must be a file under private/")
    if sha256(xbe) != target["xbe_sha256"]:
        raise ValueError("Selected executable differs from its private identity receipt")
    return xbe


def use_windows_newlines(generated):
    """PROGRAM_SHA256 authenticates the lifter's Windows output, which Python
    writes with CRLF line endings; other hosts write LF, so match those bytes."""
    if sys.platform == "win32":
        return
    for path in generated.iterdir():
        if path.is_file():
            data = path.read_bytes()
            converted = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
            # runtime-sources hard-links these files, so a rewrite would recompile them.
            if converted != data:
                path.write_bytes(converted)


def linux_compilers():
    """Clang for the generated program, as on Windows and macOS: on the largest chunk
    it takes half GCC 13's memory (0.3 GB, not 0.6 GB) and less than half the time.
    CC or CXX in the environment, or no clang on PATH, keeps CMake's own choice."""
    if os.environ.get("CC") or os.environ.get("CXX"):
        return None
    c, cxx = shutil.which("clang"), shutil.which("clang++")
    return (c, cxx) if c and cxx else None


def available_memory():
    """Bytes the build can take: MemAvailable on Linux, within a container's cgroup
    limit, and half the RAM elsewhere."""
    memory = None
    try:
        with open("/proc/meminfo", encoding="ascii") as meminfo:
            memory = next(int(line.split()[1]) * 1024 for line in meminfo if line.startswith("MemAvailable:"))
    except (OSError, ValueError, IndexError, StopIteration):
        pass
    if memory is None:
        try:
            return os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE") // 2
        except (AttributeError, OSError, ValueError):
            return None
    # cgroup v2, then v1; "max" or a missing file means no limit. Usage counts the
    # page cache, so take out the inactive part, as Docker does.
    for folder, limit, usage, cache in (("/sys/fs/cgroup", "memory.max", "memory.current", "inactive_file"),
                                        ("/sys/fs/cgroup/memory", "memory.limit_in_bytes",
                                         "memory.usage_in_bytes", "total_inactive_file")):
        try:
            with open(f"{folder}/{limit}", encoding="ascii") as limit_file, \
                    open(f"{folder}/{usage}", encoding="ascii") as usage_file:
                cap, used = int(limit_file.read()), int(usage_file.read())
        except (OSError, ValueError):
            continue
        try:
            with open(f"{folder}/memory.stat", encoding="ascii") as stat:
                used -= next(int(line.split()[1]) for line in stat if line.split()[0] == cache)
        except (OSError, ValueError, IndexError, StopIteration):
            pass
        memory = min(memory, max(0, cap - used))
    return memory


def drop_stale_cache(build_dir, compiler, generator=None):
    """CMake keeps a cache's first compiler and generator, so drop a cache that
    names another one (and stale Makefile / FetchContent subbuild metadata when
    changing generators)."""
    def matches(path, var, value):
        return bool(re.search(rf"^{var}:\w+={re.escape(value)}$",
                              path.read_text(encoding="utf-8", errors="replace"), re.M))

    cache = build_dir / "CMakeCache.txt"
    deps = build_dir / "_deps"
    if cache.is_file():
        if compiler and not matches(cache, "CMAKE_C_COMPILER", compiler):
            cache.unlink()
            return
        if generator and not matches(cache, "CMAKE_GENERATOR", generator):
            cache.unlink()
            shutil.rmtree(build_dir / "CMakeFiles", ignore_errors=True)
            shutil.rmtree(deps, ignore_errors=True)
            return
    # A failed 0.7.0 upgrade already dropped the root cache (or rewrote it with
    # Ninja) while leaving old MinGW Makefiles caches in _deps/*-subbuild.
    if generator and deps.is_dir() and any(
            not matches(sub_cache, "CMAKE_GENERATOR", generator)
            for sub_cache in deps.glob("*/CMakeCache.txt")):
        cache.unlink(missing_ok=True)
        shutil.rmtree(build_dir / "CMakeFiles", ignore_errors=True)
        shutil.rmtree(deps, ignore_errors=True)


def drop_moved_cache(build_dir, source_dir):
    """CMake refuses a cache, and FetchContent subbuilds, configured at another path, so
    a renamed or moved folder clears them. Downloaded _deps/*-src folders stay."""
    def recorded(cache, var):
        match = re.search(rf"^{var}:\w+=(.+)$", cache.read_text(encoding="utf-8", errors="replace"), re.M)
        return match and os.path.normcase(os.path.realpath(match.group(1).strip()))

    def same(path, value):
        return value is None or value == os.path.normcase(os.path.realpath(path))

    deps = build_dir / "_deps"
    stale = False
    for cache in [build_dir / "CMakeCache.txt", *deps.glob("*/CMakeCache.txt")]:
        if cache.is_file():
            stale = stale or not same(cache.parent, recorded(cache, "CMAKE_CACHEFILE_DIR"))
    root = build_dir / "CMakeCache.txt"
    if root.is_file() and not same(source_dir, recorded(root, "CMAKE_HOME_DIRECTORY")):
        stale = True
    if stale:
        print("Build folder moved; clearing stale CMake cache...", flush=True)
        (build_dir / "CMakeCache.txt").unlink(missing_ok=True)
        shutil.rmtree(build_dir / "CMakeFiles", ignore_errors=True)
        for stale_dir in [*deps.glob("*-subbuild"), *deps.glob("*-build")]:
            shutil.rmtree(stale_dir, ignore_errors=True)


def build_jobs(clang, cpus=None, memory=None):
    """Compile jobs outside Windows: as many as the CPUs, while every generated chunk
    compiling at once (512 MiB each with clang, 1 GiB with GCC — ~1.8x observed peak
    RSS on --split 250 at -O2 -fno-inline-functions) still fits in memory."""
    cpus = cpus or os.cpu_count() or 1
    if memory is None:
        return min(4, cpus)
    return max(1, min(cpus, memory // ((512 if clang else 1024) << 20)))


def runner_path(root=ROOT, vulkan=False):
    """The Windows runner builds with llvm-mingw in its own folder, so an old MSVC cache cannot clash.
    Windows also builds a Vulkan runner; elsewhere the one runner already renders through SDL_GPU."""
    if sys.platform == "win32":
        return root / f"build/recomp-program-mingw/recomp_program_runner{'_vulkan' if vulkan else ''}.exe"
    return root / "build/recomp-program/recomp_program_runner"


def shader_cache(root=ROOT):
    """The folder both presenters keep compiled draw shaders in; run_game.py sets it too."""
    return root / "private/shader-cache"


def precompile_shaders(logs):
    """Fill the shader cache the next launch reads, so no draw shader compiles during play.

    The game compiles the same shaders at boot when this fails, so a failure only warns.
    """
    xbe = selected_xbe()
    env = os.environ.copy()
    env["RECOMP_SHADER_CACHE"] = str(shader_cache(ROOT))
    runners = [runner_path()] + ([runner_path(vulkan=True)] if sys.platform == "win32" else [])

    def run_one(runner):
        log_path = logs / f"precompile-{runner.stem}.log"
        start = time.monotonic()
        try:
            with log_path.open("wb") as log:
                code = subprocess.call([str(runner), "--xbe", str(xbe), "--precompile-shaders"],
                                       stdout=log, stderr=subprocess.STDOUT, env=env)
        except OSError as error:
            return (f"Warning: could not run {runner.name} to fill the shader cache ({error}); "
                    "the game compiles its draw shaders at the next launch.")
        elapsed = time.monotonic() - start
        if code:
            return (f"Warning: {runner.name} could not fill the shader cache (exit code {code}); "
                    f"the game compiles its draw shaders at the next launch (log: {log_path}).")
        return f"Precompiled draw shaders for {runner.name} in {elapsed:.1f} s (log: {log_path})"

    if len(runners) > 1:
        with ThreadPoolExecutor(max_workers=len(runners)) as pool:
            messages = list(pool.map(run_one, runners))
    else:
        messages = [run_one(r) for r in runners]
    for message in messages:
        print(message, flush=True)


def program_manifest(generated):
    chunks = sorted(generated.glob("recomp_[0-9][0-9][0-9][0-9].c"))
    if not chunks or [p.name for p in chunks] != [f"recomp_{i:04d}.c" for i in range(len(chunks))]:
        raise ValueError("Generated program has no chunks or a gap in its chunk sequence")
    members = chunks + [generated / "recomp_dispatch.c", generated / "recomp_funcs.h"]
    manifest = "".join(f"{p.name}\t{p.stat().st_size}\t{sha256(p)}\n" for p in members)
    ebp = sum(p.read_text(encoding="utf-8").count("\n    uint32_t ebp;\n")
              for p in members if p.suffix == ".c")
    return hashlib.sha256(manifest.encode("utf-8")).hexdigest(), ebp


def write_receipt(path, receipt):
    """Replace the receipt whole, so run_game.py never reads half of one."""
    partial = path.with_name(path.name + ".partial")
    partial.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    os.replace(partial, path)


def reusable_program(receipt_path, generated, recipe, validated):
    """The receipt, when its program comes from this exact recipe and is unchanged:
    lifting again would write the same files and takes minutes. Otherwise None."""
    try:
        receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
        manifest = program_manifest(generated)
    except (OSError, ValueError):
        return None
    if (isinstance(receipt, dict) and receipt.get("recipe") == recipe
            and manifest == (receipt.get("manifest_sha256"), receipt.get("ebp_count"))
            and (not validated or manifest == (PROGRAM_SHA256, PROGRAM_EBP))):
        return receipt
    return None


def lifter_revision():
    if not (LIFTER / ".git").exists():
        # A release ZIP ships the pinned lifter as plain files, without Git.
        manifest = json.loads((ROOT / "public-export.json").read_text(encoding="utf-8"))
        return next(link["commit"] for link in manifest["gitlinks"] if link["path"] == "tools/xboxrecomp")
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=LIFTER, text=True).strip()
    if subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=no"], cwd=LIFTER):
        raise ValueError("Commit lifter changes and update its pin before generating")
    return revision


def merge_functions(path):
    """Join the committed function shards into the lifter's functions.json."""
    functions = [entry for shard in sorted(FUNCTIONS.glob("*.json"))
                 for entry in json.loads(shard.read_text(encoding="utf-8"))]
    path.write_text(json.dumps(functions), encoding="utf-8")


def write_functions(disasm):
    """Replace the committed shards with a fresh disassembly, under the public file-size limit."""
    functions = json.loads((disasm / "functions.json").read_text(encoding="utf-8"))
    for old in FUNCTIONS.glob("*.json"):
        old.unlink()
    for index in range(0, len(functions), 1000):
        rows = [json.dumps({k: v for k, v in entry.items() if k not in ("calls_to", "called_by")})
                for entry in functions[index:index + 1000]]
        (FUNCTIONS / f"{index // 1000:02d}.json").write_text(
            "[\n" + ",\n".join(rows) + "\n]\n", encoding="utf-8", newline="\n")


def extracted_disc(imported):
    """An extraction's disc: its own folder until a build succeeds, then the
    play folder that holds every file of it."""
    disc = imported / "disc"
    return disc if disc.is_dir() else imported.with_name("play-disc")


def drop_owned_extraction():
    """Make the play folder from the extraction, select the executable there,
    then drop the extraction's disc and keep its receipt. The play folder
    hard-links every file, and Explorer counts each link, so the install read
    as two discs. An extraction holding saves is never changed."""
    from run_game import prepare_disc  # run_game imports this module
    imported, play = ROOT / "private/imported-disc", ROOT / "private/play-disc"
    disc = imported / "disc"
    if not disc.is_dir() or (disc / ".recomp-storage").exists():
        return

    def same_file(path):
        # A play folder from an earlier import, or another dump, has the same names.
        copy = play / path.relative_to(disc)
        return copy.is_file() and (os.path.samefile(path, copy) or (
            copy.stat().st_size == path.stat().st_size and sha256(copy) == sha256(path)))

    # The build already succeeded, so a failure here only keeps the extraction.
    try:
        prepare_disc(disc, play)
        if not all(same_file(path) for path in disc.rglob("*") if path.is_file()):
            print(f"Kept {disc}: {play} holds a different disc", flush=True)
            return
        select_xbe(play)
        # Renamed first, so a file a scan holds open never leaves a partial disc behind.
        aside = imported / "disc.old"
        shutil.rmtree(aside, ignore_errors=True)
        disc.rename(aside)
    except (OSError, ValueError) as error:
        print(f"Kept {disc}: {error}", flush=True)
        return
    shutil.rmtree(aside, ignore_errors=True)


def select_xbe(disc):
    for xbe in sorted(disc.glob("*.xbe")):
        if sha256(xbe) == XBE_SHA256:
            path = ROOT / "private/target.json"
            target = json.loads(path.read_text(encoding="utf-8")) if path.is_file() else {}
            target.update(xbe_path=xbe.relative_to(ROOT).as_posix(), xbe_sha256=XBE_SHA256)
            path.write_text(json.dumps(target, indent=2) + "\n", encoding="utf-8")
            return
    raise ValueError("This build supports only Dead or Alive Ultimate (Xbox, USA) Disc 2")


def import_disc(iso, extractor=None):
    """Extract a user's ISO once into private/imported-disc and select its game executable."""
    if not iso.is_file():
        raise ValueError("Choose your Dead or Alive Ultimate Disc 2 ISO and build again")
    imported = ROOT / "private/imported-disc"
    receipt = imported / "receipt.json"
    if receipt.is_file() and extracted_disc(imported).is_dir():
        print("Checking the ISO against the existing extraction...", flush=True)
        if json.loads(receipt.read_text(encoding="utf-8"))["iso_sha256"] == sha256(iso):
            print(f"Using the disc already extracted to {extracted_disc(imported)}", flush=True)
        else:
            # Stage first, so picking the wrong ISO cannot destroy a usable import.
            staging = imported.with_name(imported.name + ".staging")
            if staging.exists():
                print(f"Removing the old staged extraction in {staging}", flush=True)
                shutil.rmtree(staging)
            bundled = ROOT / "tools/artifacts/extract-xiso.exe"
            try:
                extract(iso, staging, extractor or (bundled if bundled.is_file() else extract_xiso(ROOT)))
                if not any(sha256(xbe) == XBE_SHA256 for xbe in (staging / "disc").glob("*.xbe")):
                    raise ValueError("This build supports only Dead or Alive Ultimate (Xbox, USA) Disc 2")
                shutil.rmtree(imported)
                staging.rename(imported)
                print(f"Swapped in the staged disc at {imported / 'disc'}", flush=True)
            finally:
                if staging.exists():
                    shutil.rmtree(staging)
    # A receipt without its disc, or the play folder made from it, is unfinished too.
    if not (receipt.is_file() and extracted_disc(imported).is_dir()):
        if imported.exists():
            print(f"Removing the unfinished extraction in {imported}", flush=True)
            shutil.rmtree(imported)
        bundled = ROOT / "tools/artifacts/extract-xiso.exe"
        extract(iso, imported, extractor or (bundled if bundled.is_file() else extract_xiso(ROOT)))
    select_xbe(extracted_disc(imported))


def installed_version(root=ROOT):
    """The release ZIP's VERSION, or None in a source checkout."""
    version = root / "VERSION"
    return version.read_text(encoding="utf-8").strip() if version.is_file() else None


def on_steamos():
    try:
        return "ID=steamos" in Path("/etc/os-release").read_text().splitlines()
    except OSError:
        return False


@contextlib.contextmanager
def build_lock():
    """Builds take turns: any cmake that starts in a build tree deletes its CMakeFiles/CMakeScratch, so a
    second build (the launcher's BUILD beside an update's rebuild, two launches) fails the first one's
    configure with "Cannot find source file ... CheckIncludeFile.c". The OS frees the lock on exit."""
    lock_path = ROOT / "private/build.lock"
    lock_path.parent.mkdir(exist_ok=True)
    with open(lock_path, "w") as lock:
        if sys.platform == "win32":
            import msvcrt
            waiting = False
            while True:
                try:
                    msvcrt.locking(lock.fileno(), msvcrt.LK_LOCK, 1)  # tries for about 10 s, then raises
                    break
                except OSError as error:
                    if error.errno not in (errno.EDEADLOCK, errno.EACCES):  # not another build's lock
                        raise
                    if not waiting:
                        print("Another build is running; waiting for it to finish.", flush=True)
                        waiting = True
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX)
        yield


def build(build_only=False, lift_only=False, iso=None, disassemble=False, extractor=None, update=False):
    # An ISO build and run_game.py's rebuild after an update pin Capstone and check the validated program.
    checked = iso is not None or update
    windows = sys.platform == "win32"
    if windows and (ROOT / "tools/cmake/bin").is_dir():  # the Windows release ZIP carries CMake
        os.environ["PATH"] = os.pathsep.join([str(ROOT / "tools/cmake/bin"), os.environ.get("PATH", "")])
    # SDL3's Wayland header step hands the build path to /bin/sh unquoted; spaces survive, these do not.
    if (sys.platform.startswith("linux") and not lift_only
            and set(str(ROOT)) & set("()&;|<>`$'\"\\*?[]!#~{}\n")):
        raise ValueError(f"Rename or move {ROOT} to a folder without ( ) or other shell symbols"
                         " in its path, such as DOA2U-0.1.8-Alpha, and run the build again")
    # SteamOS has no compiler or pip; inside build_steamdeck.sh's container os-release names Ubuntu.
    if iso is not None and sys.platform.startswith("linux") and on_steamos():
        raise ValueError("SteamOS cannot build the game itself. Run ./build_steamdeck.sh with the ISO,"
                         " or choose BUILD in ./launcher.sh; see docs/building.md")
    # Check the tools before extracting, so a missing one stops before the long ISO import.
    if checked:
        if shutil.which("cmake") is None:
            raise ValueError("Install CMake 3.20 or newer and add it to PATH")
        if not windows and shutil.which("ninja") is None:
            raise ValueError("Install Ninja and add it to PATH")
        missing = []
        try:
            import capstone
            if capstone.__version__ != CAPSTONE:
                missing.append(f"capstone=={CAPSTONE}")
        except ImportError:
            missing.append(f"capstone=={CAPSTONE}")
        if missing:
            if importlib.util.find_spec("pip") is None:
                raise ValueError(f"{sys.executable} has no pip to install Capstone {CAPSTONE}."
                                 " Run ./build_game.sh, which sets up private/venv, or install pip")
            subprocess.check_call([sys.executable, "-m", "pip", "install", *missing])
            if "capstone" in sys.modules:
                if update and not os.environ.get("RECOMP_CAPSTONE_RETRY"):
                    # run_game.py's rebuild cannot be asked to run again: build in a fresh Python, which
                    # imports the new Capstone, once (a shadowed install must not loop). Not os.execv:
                    # on Windows the caller would see this exit at once.
                    raise SystemExit(subprocess.call([sys.executable, *sys.argv],
                                                     env={**os.environ, "RECOMP_CAPSTONE_RETRY": "1"}))
                raise ValueError(f"Updated Capstone to {CAPSTONE}; run the build again")
        try:
            import PIL  # noqa: F401
        except ImportError:
            # Pillow only draws the dedication card, which run_game.py skips without it, so a
            # Python with no prebuilt Pillow (pip would otherwise try a source build) must not stop the build.
            if subprocess.call([sys.executable, "-m", "pip", "install", "--only-binary", "pillow",
                                f"pillow>={PILLOW}"]):
                print("Could not install Pillow, so the dedication card will be skipped. Check the pip error above;"
                      " a new Python version may have no prebuilt Pillow yet.")
    if iso is not None:
        import_disc(iso, extractor)
    # Fetch the compiler and Ninja before the long lift, so a failed download stops early.
    compiler = llvm_mingw(ROOT) if windows and not lift_only else None
    ninja_exe = ninja(ROOT) if windows and not lift_only else None
    build_dir = runner_path().parent
    linux_cc = linux_compilers() if sys.platform.startswith("linux") and not lift_only else None
    background_pool = None
    prefetch_future = ffmpeg_future = None
    if not lift_only:
        # Overlap CMake archive downloads (and Windows ffmpeg, or first-run Linux SDL3 cache build)
        # with the lift and compile.
        background_pool = ThreadPoolExecutor(max_workers=2 if windows else 1)

        def prepare_cmake():
            prefetch_cmake_downloads(build_dir)
            if sys.platform.startswith("linux"):
                sdl_jobs = max(2, (os.cpu_count() or 4) // 2)
                return ensure_linux_sdl3_cache(build_dir, compilers=linux_cc, jobs=sdl_jobs)
            return None

        prefetch_future = background_pool.submit(prepare_cmake)
        if windows:
            def fetch_ffmpeg():
                try:
                    ffmpeg(ROOT)
                except (OSError, ValueError) as error:
                    print(f"{error} The DOA4 hit voices and soundtrack need an ffmpeg on PATH until a build fetches one.")

            ffmpeg_future = background_pool.submit(fetch_ffmpeg)
    try:
        import capstone
        xbe = selected_xbe()
        revision = lifter_revision()
        work = ROOT / "private/program"
        work.mkdir(parents=True, exist_ok=True)
        logs = ROOT / "private/build-logs" / uuid.uuid4().hex[:8]
        logs.mkdir(parents=True)
        generated, disasm, functions = work / "generated", work / "disasm", work / "functions.json"
        receipt_path = work / "receipt.json"

        def program_recipe():
            return dict(xbe_sha256=sha256(xbe), lifter_commit=revision, capstone=capstone.__version__,
                        functions_sha256=sha256(functions), split=PROGRAM_SPLIT)

        reuse = recipe = None
        if not (build_only or lift_only or disassemble):
            merge_functions(functions)
            recipe = program_recipe()
            reuse = reusable_program(receipt_path, generated, recipe, checked)
            if reuse:
                print("The generated program already matches this executable and lifter; skipping the lift.", flush=True)
        lift = [] if build_only or reuse else ["xbe-parser", "disasm", "lift"] if disassemble else ["lift"]
        progress = Progress(lift + ([] if lift_only else ["configure", "build"]))
        if disassemble:
            analysis = work / "analysis.json"
            progress.run([sys.executable, "-u", "-m", "tools.xbe_parser", xbe, "--json", analysis],
                         logs / "xbe-parser.log", LIFTER)
            progress.run([sys.executable, "-u", "-m", "tools.disasm", xbe, "-o", disasm,
                          "--analysis-json", analysis,
                          "--seed-functions", ROOT / "tools/doa2u/seed_functions.json"],
                         logs / "disasm.log", LIFTER)
            write_functions(disasm)
        if recipe is None:  # build-only, lift-only, or shards rewritten by the disassembly
            merge_functions(functions)
            recipe = program_recipe()
        if reuse:
            receipt = reuse
        elif build_only:
            receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
            if receipt["recipe"] != recipe:
                raise ValueError("Generated receipt belongs to a different executable or lifter recipe")
            if program_manifest(generated) != (receipt["manifest_sha256"], receipt["ebp_count"]):
                raise ValueError("Generated program differs from its authenticated receipt")
        else:
            progress.run([sys.executable, "-u", str(ROOT / "tools/lift_parallel.py"), xbe,
                        "--split", str(PROGRAM_SPLIT), "--game-name", "Dead or Alive 2 Ultimate",
                        "--functions", functions, "--gen-dir", generated,
                        "--output-dir", work / "metadata"], logs / "lift.log", ROOT)
            use_windows_newlines(generated)
            manifest, ebp = program_manifest(generated)
            if checked and (manifest, ebp) != (PROGRAM_SHA256, PROGRAM_EBP):
                raise ValueError(f"Generated program {manifest} differs from the validated {PROGRAM_SHA256}")
            receipt = dict(recipe=recipe, manifest_sha256=manifest, ebp_count=ebp)
            write_receipt(receipt_path, receipt)
        if lift_only:
            return
        cached_sdl3 = None
        if prefetch_future is not None:
            try:
                cached_sdl3 = prefetch_future.result()
            except Exception as error:  # best-effort: CMake downloads and builds SDL3 itself
                print(f"Warning: preparing CMake downloads failed ({error}); configure fetches them.", flush=True)
        drop_moved_cache(build_dir, ROOT / "recomp-runtime")
        if windows:
            drop_stale_cache(build_dir, None, "Ninja")
            generator = ["-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                         f"-DCMAKE_MAKE_PROGRAM={ninja_exe.as_posix()}",
                         f"-DCMAKE_C_COMPILER={compiler.as_posix()}",
                         f"-DCMAKE_CXX_COMPILER={compiler.with_name('clang++.exe').as_posix()}"]
        else:
            generator = ["-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release"]
        clang = sys.platform == "darwin"  # Apple's cc is clang
        if sys.platform.startswith("linux"):
            if cached_sdl3 is not None:
                generator += [f"-DSDL3_DIR={cached_sdl3.as_posix()}", "-DRECOMP_COPY_SDL3=ON"]
            generator.append("-DRECOMP_FETCH_SDL3=ON")  # used only when the system and cache have no SDL3
            compilers = linux_cc
            if compilers:
                generator += [f"-DCMAKE_C_COMPILER={compilers[0]}", f"-DCMAKE_CXX_COMPILER={compilers[1]}"]
            # The compiler CMake will use: clang, else CC, else cc.
            compiler = compilers[0] if compilers else shutil.which(os.environ.get("CC") or "cc")
            # Clang passed by name may be a ccache link; CC or cc is clang if its name or target says so.
            clang = bool(compilers) or (compiler is not None and any(
                "clang" in name for name in (Path(compiler).name, Path(compiler).resolve().name)))
            drop_stale_cache(build_dir, compiler)
        progress.run(["cmake", "-S", ROOT / "recomp-runtime", "-B", build_dir, *generator,
                    f"-DRECOMP_PROGRAM_DIR={generated.as_posix()}",
                    f"-DRECOMP_XBE_SHA256={recipe['xbe_sha256']}",
                    f"-DRECOMP_PROGRAM_MANIFEST_SHA256={receipt['manifest_sha256']}",
                    f"-DRECOMP_PROGRAM_EBP_EXPECTED={receipt['ebp_count']}"], logs / "configure.log")
        # Linux builds the settings launcher beside the runner; SteamOS has no compiler.
        # recomp_adx_encode: tools/import_soundtrack.py encodes DOA4's music for the Jukebox with it.
        targets = ["recomp_program_runner", "recomp_adx_encode"] + (["recomp_launcher"] if sys.platform.startswith("linux") else [])
        if windows:
            targets.append("recomp_program_runner_vulkan")
        # Generated chunks are large; outside Windows, size the jobs to the free memory.
        jobs = str(os.cpu_count() or 4) if windows else str(build_jobs(clang, memory=available_memory()))
        progress.run(["cmake", "--build", build_dir, "--parallel", jobs,
                    "--target", *targets], logs / "build.log")
        receipt["runner_sha256"] = sha256(runner_path())
        if windows:
            receipt["vulkan_runner_sha256"] = sha256(runner_path(vulkan=True))
        # run_game.py builds again when an update changes the release ZIP's VERSION.
        receipt["version"] = installed_version()
        write_receipt(receipt_path, receipt)
        precompile_shaders(logs)
        if iso is not None and not build_only:
            drop_owned_extraction()
    finally:
        if ffmpeg_future is not None:
            ffmpeg_future.result()
        if background_pool is not None:
            background_pool.shutdown(wait=True)


def soundtrack(args, warning):
    """Run tools/import_soundtrack.py. Its albums are optional for playing, so a failure only warns."""
    result = subprocess.call([sys.executable, str(ROOT / "tools" / "import_soundtrack.py"), *map(str, args)])
    if result:
        print(f"Could not finish the Jukebox soundtrack: import_soundtrack.py exited with {result}, {warning}")
    return result


def update_soundtrack():
    """The Jukebox's DOA1U and DOA2U Movies albums: the disc's DOA1 music and its movies'
    (tools/import_soundtrack.py). A full build's drop_owned_extraction deletes the extraction's
    disc, leaving the play folder; a build-only run still has the extraction to read."""
    disc = extracted_disc(ROOT / "private/imported-disc")
    doa1 = ROOT / "jukebox" / "doa1u" / "tracks.txt"
    movies = ROOT / "jukebox" / "doa2u-movies" / "tracks.txt"
    if not (movies.is_file() and doa1.is_file()) and (disc / "DOA2" / "bgm.afs").is_file():
        soundtrack([disc], "so the movies' music is missing; the game still plays.")
    # Imported albums play as loud as DOA2U's own music (once per album; needs recomp_adx_encode).
    if (ROOT / "jukebox").is_dir():
        soundtrack(["--level"], "so imported albums keep their own loudness.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path, nargs="?",
                        help="Import this Disc 2 ISO and build the validated program")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--build-only", action="store_true", help="Rebuild authenticated generated sources")
    modes.add_argument("--lift-only", action="store_true", help="Generate without building the runner")
    modes.add_argument("--disassemble", action="store_true",
                       help="Rewrite tools/doa2u/functions from a fresh disassembly, then build")
    modes.add_argument("--update", action="store_true",
                       help="Rebuild from private/play-disc after an update, checked like an ISO build")
    parser.add_argument("--extractor", help="extract-xiso to use instead of the one on PATH")
    args = parser.parse_args()
    try:
        with build_lock():
            build(args.build_only, args.lift_only, args.iso, args.disassemble, args.extractor, args.update)
    except (OSError, ValueError, KeyError, ImportError, subprocess.CalledProcessError) as error:
        print(f"Build failed: {error}", file=sys.stderr)
        return 1
    # A lift-only run builds no recomp_adx_encode, so its soundtrack steps would only half work.
    if not args.lift_only:
        update_soundtrack()
    if args.iso is not None:
        print("Build complete. " + ("Run DOA2U.exe to play." if sys.platform == "win32"
                                    else "Run ./launcher.sh to play."))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
