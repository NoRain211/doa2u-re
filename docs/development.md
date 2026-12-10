# Development

Building, testing and packaging the port from a source checkout. Players
should use the release ZIP described in the [README](../README.md).

## Toolchain

**Requirements:** Windows 10/11 x64, internet access for the first build, and
your Disc 2 ISO with about 6 GB free. The ZIP carries Python (with Capstone,
Pillow and truststore), CMake and the pinned
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) compiler in
`tools\llvm-mingw`, so there is nothing to install. A source checkout downloads
llvm-mingw (190 MB) there on first build and checks its SHA-256; neither needs
Visual Studio or administrator approval. If `tools\llvm-mingw` is missing and a
`clang.exe` with `mingw32-make.exe` beside it is on PATH (for example winget's
llvm-mingw), the build uses that copy instead, without the version pin or
SHA-256 check.

The first launch copies about 700 MB of the game's disc archives into its
hard-disk cache, which takes a few seconds. Saves and the cache
live in `private\play-disc`. The package contains tools and source, never a
prebuilt runner or game data. GitHub's automatic source archives lack the
pinned lifter and extractor; use the release ZIP.

## Build from source

The public tests need no game files or lifter checkout:

```powershell
git clone https://github.com/NoRain211/doa2u-re.git
cd doa2u-re
python -m unittest discover -s tools -p "test_*.py"
python tools/public_export.py verify --require-public-tree
cmake -S recomp-runtime -B build/recomp-runtime
cmake --build build/recomp-runtime --config Debug
ctest --test-dir build/recomp-runtime -C Debug --output-on-failure
```

To also test real PCM consumption on this PC's audio endpoint, configure with
`-DRECOMP_NATIVE_AUDIO_TEST=ON`. Passing tests does not establish game
compatibility.

To build the game from a clone, initialize the lifter and pass your ISO:

```powershell
git submodule update --init tools/xboxrecomp
python tools/package_test.py --launchers .
python tools/build_game.py <your-disc-2.iso>
python tools/run_game.py --play
```

The importer extracts the disc once into `private/imported-disc` with XboxDev
[extract-xiso](https://github.com/XboxDev/extract-xiso) (on PATH, or bundled
in the release ZIP), selects the game executable by its SHA-256 and leaves
the ISO unchanged. Only that hash is published, in `tools/build_game.py`.
A different ISO is staged first and replaces that extraction and receipt only if it verifies; a wrong disc keeps the previous import.
After a successful build the disc moves to `private/play-disc` and the
extraction keeps only its receipt, so the install holds one copy of the disc.
After a runtime change, `python tools/build_game.py --build-only` reuses the
authenticated lift; `--lift-only` generates without building. Generated C,
receipts and logs stay in `private/`.
The lift reads the committed function list in `tools/doa2u/functions`;
`--disassemble` rebuilds that list from the executable (about 25 minutes)
after a change to `tools/doa2u/seed_functions.json` or the lifter pin.

`tools/doa2u/function_status.json` is the decompilation registry. It records
the Ghidra name for each tracked function and, once it is more than a name,
its `status` (`named`, `decompiled`, `bound` or `tested`). A bound or tested
entry also names the host `source` and `symbol`; the runtime replacement stays
in `recomp-runtime/program_manual.c` or the adapter's own manual lookup. Raw
decompiler output, generated C and retail bytes stay under `private/`.

The README's progress table is generated from this registry. For whole-binary
progress (functions and x86 bytes across game-owned `.text` vs SDK/middleware)
and hygiene checks (duplicate bindings, untested `RECOMP_DECOMP` groups, and
registry/README drift), run `python tools/decomp_audit.py --clusters --check`.
See [Decompilation guide](decomp-guide.md) and
[ADR 0002](adr/0002-decompilation-architecture.md) for the long-term module
architecture and subsystem map.

The initial `decompiled` entries are the named functions that already carry a
Ghidra comment; the rest stay `named` until their bodies are worked through.
`python -m unittest discover -s tools -p "test_*.py"` checks every registry
address against the committed function list and checks bound symbols exist.
Refresh names and tags with `tools/doa2u/ghidra/ExportFunctionStatus.py` from
Ghidra's Script Manager against `DOA2.xbe`; add that folder to Ghidra's script
directories or load it through GhidrAssistMCP. It keeps existing statuses and
accepts the registry path as its first argument. Names outside
`tools/doa2u/functions` are skipped and reported; add those addresses to
`seed_functions.json` and regenerate the list first.

`run_game.py` takes the launcher's settings as switches, and
`--seconds <n>` runs a bounded probe instead of `--play`:

```powershell
python tools/run_game.py --play --resolution 2160 --widescreen --msaa 8 --smaa --sharpen medium --ao
python tools/run_game.py --play --no-widescreen --msaa 1 --no-smaa --sharpen off
python tools/run_game.py --play --resolution 1440 --screen 3440:1440
```

The game picks its own 16:9 camera and menu layouts from the dashboard video
setting, and the presenter shows that image at 16:9.
`--screen W:H` (`RECOMP_D3D_WIDESCREEN=W:H`), from 4:3 to 4:1, keeps that
widescreen mode in another shape: the runner widens the game's projection to
it, so the 3D view fills the screen at the same height, and the presenter
keeps the 16:9 HUD and menus in their shape in the screen's center. The
launcher's **16:10**, **21:9** (the primary monitor's own shape on a 21:9
display, else 64:27) and
**32:9** choices set it. A Live fight hashes only the fight, so each player
keeps their own shape there; the presenter fits the game's 4:3 or 16:9
picture into the window. A fullscreen window fills the screen in
any shape, with black bars around a picture of another shape; the SDL_GPU
window is resizable and fits the picture the same way. MSAA resolves before
SMAA, and gamma applies last; **Sharpening** adds AMD FidelityFX CAS after
anti-aliasing, from **Off** through **Low**, **Medium** and **High**
(`--sharpen off|low|medium|high`, or `RECOMP_D3D_SHARPEN=0`, `0.3`, `0.6` or
`1`). **Ambient occlusion** (`--ao`, or `RECOMP_D3D_AO=1`) darkens creases and
contact areas of the 3D scene; it runs before the HUD and screen effects, so
they stay as the game drew them, and it is off by default. **Lighting:
Per-pixel** (`--lighting per-pixel`, `RECOMP_D3D_LIGHTING=per-pixel`) evaluates
the game's fixed-function lights for each pixel instead of each vertex, so
point lights and highlights fall between vertices; it changes the authentic
look and is off by default. The launcher, PC SETTINGS and `run_game.py` stop
MSAA at 8x, the most NVIDIA and AMD GPUs offer. Set on the runner itself,
`RECOMP_D3D_MSAA=16` or `32` still asks Direct3D 11 for more on a GPU that has
it, until a graphics row changes in PC SETTINGS. A count the GPU lacks falls
back to the highest it supports. **Display Mode** in the game's **PC SETTINGS**
page chooses a window, borderless fullscreen over its monitor, or exclusive
fullscreen at the monitor's mode, and applies at once. **Frame Rate**
(`--fps 60|120|180|240`, `RECOMP_D3D_FPS=120|180|240`, or PC SETTINGS >
**Display** > **Frame Rate**) runs opt-in native presenter frame interpolation
(keeping the game simulation untouched at 60 Hz, safe for rollback netplay) and
applies at once; `60` leaves interpolation off. Options passed to
`run_game.py` bypass the settings window. The build fetches pinned, hash-verified copies of SDL3,
[upstream SMAA](https://github.com/iryoku/smaa) and
[Dear ImGui](https://github.com/ocornut/imgui), which draws the free camera's panel.

At first launch `run_game.py` builds an image from
`private/dedication-photo.jpg` (shipped in the release ZIP) with Pillow.
Choose **Dedication: Hide** on the launcher's **GAMEPLAY** page or the game's
**PC SETTINGS** page, or pass `--no-dedication-card` to `run_game.py`, to skip it.
`--no-unlock-all`, or **Unlocks: Earn** on the launcher's **GAMEPLAY** page, turns
off the automatic character and costume unlock, so unlocks come from play.
With the unlock on, saves and the game's awards still keep to what each
profile earned, so turning it off gives the profile back with its own
unlocks. Profiles saved by builds before this change keep the unlocks those
builds saved.

`--random-cpu-costumes`, or **CPU Costumes: Random** on the **GAMEPLAY** page,
dresses CPU opponents in Story, Time Attack, Survival and Team in random
unlocked costumes where the game would give their first one. Story's special
picks, such as a costume about to unlock, stay. It stays off while logged on
to DOA ONLINE.

To package a release ZIP from a clean checkout:

```powershell
python tools/package_test.py 0.7.6
python tools/package_test.py 0.7.6 --platform macos
python tools/package_test.py 0.7.6 --platform linux
```

It zips the files of committed HEAD that building and playing on that platform
need, the pinned lifter's lift and licenses, and the photo from
`private/release-assets/`. The Windows launchers embed `private/launcher-icon.ico`,
the macOS and Linux ZIPs carry `private/launcher-icon.png`, and packaging stops
without the one it needs. Developer notes, tests outside the build and other
platforms' launchers and backends stay out; `tools/package_test.py` lists them.
The Windows ZIP adds extract-xiso and its license
with [test-release.md](test-release.md) as `README.txt`; the macOS and
Linux ZIPs use [test-release-macos.md](test-release-macos.md) and
[test-release-linux.md](test-release-linux.md).
Each ZIP carries `VERSION`, which the updater compares, and `NETPLAY`, the
Git object IDs of `recomp-runtime`, `xbe` and the pinned `tools/xboxrecomp`
revision (`NETPLAY_TREES`). The runner's base build digest
(`RECOMP_NETPLAY_BUILD`) hashes `NETPLAY` (or, in a checkout, the same IDs
from Git) with the program manifest and executable, and startup folds loaded
mods into the digest sent to netplay and the matchmaker. Once both builds
use `NETPLAY`, a hotfix that changes only launchers, docs or packaging/update
tools (without changing the generated program manifest) keeps pairing with the
release before it; a change to the runtime, the executable reader, the lifter
pin, the generated program manifest or loaded mods splits them.
Each ZIP gets a `<zip>.sha256.json` beside it listing every file's SHA-256;
upload it with the ZIP. The updater checks it against GitHub's digest so it can
fetch only changed files; without it, updates download the whole ZIP.

## Repository layout

| Path | Contents |
| --- | --- |
| [`recomp-runtime/`](../recomp-runtime) | Runtime, kernel and input adapters, audio, D3D8 replacements, D3D11 and SDL_GPU presenters, tests |
| [`xbe/`](../xbe) | XBE parsing and hashing |
| [`tools/`](../tools) | Disc import, build, launcher, packaging and export checks; pinned lifter submodule |
| [`docs/`](.) | Bring-up notes, reuse provenance, decisions and the release README |
| `private/` | Ignored local game inputs, generated output and run evidence |

## Contributing

Translation defects are fixed in the
[lifter](https://github.com/NoRain211/xboxrecomp) and regenerated; generated
game C is never patched by hand. Read [bring-up](bring-up.md) and
[reuse](reuse.md) before changing an adapter.
