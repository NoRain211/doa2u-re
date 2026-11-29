# Building on macOS and Linux

The runner also builds natively for macOS (Apple Silicon or Intel) and Linux
x86-64, including SteamOS. It is the same lifted program and runtime as the
Windows build; only the host layer differs:

| | Windows | macOS | Linux |
|---|---|---|---|
| Rendering | Direct3D 11, or Vulkan or Direct3D 12 through SDL_GPU | Metal through SDL_GPU | Vulkan through SDL_GPU |
| Draw shaders | HLSL, D3DCompile (SDL_GPU: shaderc, then SDL_shadercross for Direct3D 12) | the same HLSL, shaderc and SPIRV-Cross | the same HLSL, shaderc |
| Audio | XAudio2 | SDL3 (CoreAudio) | SDL3 (PipeWire, PulseAudio or ALSA) |
| Input | SDL3 gamepads, keyboard | same | same |
| Fibers and threads | Win32 | `win32_compat.c` and `fiber_switch_*.S` | same |

Both presenters build their draw shaders from one HLSL source
(`recomp-runtime/d3d_draw_shader.cpp`), so a shading fix reaches every
platform. Windows builds a second runner, `recomp_program_runner_vulkan.exe`,
with the SDL_GPU presenter; the launcher's Renderer setting picks it, and the
build fetches LWJGL's `shaderc.dll` for it, plus SDL_shadercross and
Microsoft's `dxcompiler.dll` and `dxil.dll` for Direct3D 12. The rendering
differences listed below apply to it too; it keeps XAudio2. The macOS and
Linux host layer comes from the sister projects
[doaxbv-re](https://github.com/NoRain211/doaxbv-re) and
[doa3-re](https://github.com/NoRain211/doa3-re).

The Renderer setting's D3D 12 choice starts that runner with
`SDL_GPU_DRIVER=direct3d12`, which needs the two DXC DLLs beside it; its Vulkan
choice stays on Vulkan whether or not they are present.

Both presenters keep every compiled draw shader in `private/shader-cache` and
load it at the next start. The build now fills that folder itself: after the
runners link, `tools/build_game.py` runs each one with `--precompile-shaders`,
which compiles the boot shaders for every resolution, MSAA count and frame
generation choice without opening a window or a GPU device, so the first
launch after a build or update compiles nothing during play. A failed pass
only warns; the game then compiles those shaders at boot as before.
`RECOMP_SHADER_CACHE` names a different folder.

## Build from the launcher

`./launcher.sh` opens on its GAME page. Choose
your Disc 2 ISO with DISC 2 ISO, or drop it on the window, and choose BUILD. The
page shows the elapsed time and the build's latest line, and keeps the full
output in `private/build.log`; leaving while it runs asks twice, then stops it.
When it finishes, choose START GAME on the same page.

The Linux package ships a prebuilt launcher, so this page needs nothing
installed. The build it starts still needs the tools below; on SteamOS it runs
`build_steamdeck.sh`, which sets up its own container. On macOS the launcher
compiles on first use and needs the Xcode command line tools.

## macOS

Install CMake, Ninja, SDL3, the shader tools and Python 3.12 or newer:

```bash
brew install cmake ninja sdl3 shaderc spirv-cross python@3.13
```

Homebrew has no `extract-xiso`. Build it from
[XboxDev/extract-xiso](https://github.com/XboxDev/extract-xiso) and put it on
`PATH`, or pass its location with `--extractor`:

```bash
git clone https://github.com/XboxDev/extract-xiso.git
cmake -S extract-xiso -B extract-xiso/build && cmake --build extract-xiso/build
```

The lifter needs Capstone 5.0.7. Homebrew's Python refuses a global
`pip install`, so put it in the virtual environment the scripts look for:

```bash
git clone --recurse-submodules https://github.com/NoRain211/doa2u-re.git
cd doa2u-re
python3.13 -m venv private/venv
private/venv/bin/pip install capstone==5.0.7
```

Then build from your Disc 2 ISO:

```bash
./build_game.sh /path/to/disc2.iso --extractor extract-xiso/build/extract-xiso
```

Lifting takes several minutes; building again skips it while the generated
program still matches the executable and the lifter. The generated program is
checked against the same manifest hash as the Windows build, so a different
lifter or input stops the build before it compiles. The ISO is extracted once
into `private/imported-disc`, about 4.1 GB, and moved to `private/play-disc`
once the build succeeds.

`./launcher.sh` opens the same menu as the Windows launcher: resolution, MSAA,
SMAA, sharpening, ambient occlusion, widescreen and the intro skip on **VIDEO**
and stereo or 5.1 on **AUDIO**. **Start Game** on the **GAME** page saves them to
`private/launcher.json` and starts the game. A
`private/launcher-background.png` (or `.jpg` on macOS) replaces its backdrop.
`./run_game.sh` starts the game with the saved choices, and
`./run_game.sh --play --resolution 1080 --msaa 4 --widescreen` with explicit
ones. As on Windows, the game keeps its cache and saves in
`private/play-disc` and each session's log in `private/play-logs`.

## Linux and SteamOS

Linux renders with Vulkan and compiles shaders at run time with shaderc, so
the host needs `libshaderc_shared.so.1` (SteamOS includes it) or, on Debian
and Ubuntu, `libshaderc.so.1` from the `libshaderc1` package.

Build in an x86-64 distribution with CMake, Ninja, a C++17 compiler, Git,
Python 3.12 or newer with the `venv` module and SDL3's build dependencies.
A fresh container has none of these. `./install_deps.sh` installs them with
apt, dnf or pacman (`--print` only shows the command). On Ubuntu 24.04 or
Debian 13 the same packages are:

```bash
sudo apt install build-essential clang cmake ninja-build git python3-venv \
    libshaderc1 libvulkan1 mesa-vulkan-drivers \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev \
    libxkbcommon-dev libwayland-dev libegl-dev libasound2-dev libpulse-dev \
    libpipewire-0.3-dev libudev-dev libdbus-1-dev libxtst-dev
```

When no `extract-xiso` is on `PATH`, the build downloads upstream's pinned
Linux release into `private/` and checks its SHA-256. That binary needs
glibc 2.34 or newer; on other systems, build `extract-xiso` as in the macOS
section and pass it with `--extractor`. `build_game.sh` builds SDL3 when the
distribution has none:

Run these from inside the clone. `build_game.sh` sits at its top level, so
`No such file or directory` means you are in the wrong folder (`ls` should list
it). Quote the ISO path if it contains spaces:

```bash
git clone --recurse-submodules https://github.com/NoRain211/doa2u-re.git
cd doa2u-re
./build_game.sh "/path/to/disc2.iso"
```

`build_game.sh` creates `private/venv` and installs Capstone there itself, and
stops at once if CMake, Ninja, Git or a C++ compiler is missing.

The build compiles with Clang when `clang` and `clang++` are on `PATH`, as
the Windows and macOS builds do, and with the system compiler otherwise; set
`CC` and `CXX` to choose another. It runs as many compile jobs as the CPU has
threads while every generated chunk still fits in the free memory: each takes
up to about 0.8 GB with Clang and 1.6 GB with GCC. On a 16-thread PC with
24 GB free, Clang 18 compiles the game in about 3 minutes, against 8 with
GCC 13 and the former four jobs.

SteamOS has a read-only system and no compiler. On a Steam Deck, keep the
checkout under your home folder, open Konsole in Desktop Mode and run:

```bash
./build_steamdeck.sh "/path/to/disc2.iso"
```

It installs distrobox into `~/.local` when it is missing, creates an Ubuntu
24.04 container named `doa2u-build` that shares your home folder, runs
`./install_deps.sh` there and then `./build_game.sh`. The ISO must be under
your home folder too. The finished checkout runs on SteamOS itself. To do it
by hand, create a container with `distrobox create --name doa2u --image
ubuntu:24.04`, enter it and run `./install_deps.sh` and `./build_game.sh`.

`./launcher.sh` opens a
gamepad-friendly settings screen, then starts the game; `./run_game.sh`
starts the game with the saved choices.

For Steam Game Mode, add `launcher.sh` (or `run_game.sh`) with **Add a
Non-Steam Game** in Desktop Mode. Under Steam the game and launcher open full
screen. If one controller drives two player ports, turn Steam Input off for
that shortcut.

## Updating

Clone once. To update, pull into the same clone and build again without the
ISO; the build reuses the disc in `private/play-disc`, and your saves stay
there:

```bash
cd doa2u-re
git pull
git submodule update --init --recursive
./build_game.sh
```

On Steam Deck, run the last line in the build container instead (the PATH
finds the distrobox `build_steamdeck.sh` installed in `~/.local`):
`PATH="$HOME/.local/bin:$PATH" distrobox enter doa2u-build -- ./build_game.sh`.

The build lifts again only when the update changed the lifter or the function
list. Without the ISO it does not install the pinned Capstone or check that
lift against the validated program hash, so pass the ISO path when an update
changes the lifter. If it cannot find the disc, run it once with the ISO path
as before.

## Differences from the Windows build

- MSAA stops at the 8x SDL_GPU supports (Apple GPUs at 4x); a higher choice
  falls back as on Windows. SMAA runs the same upstream shader, and CAS
  sharpening follows it. With MSAA, ambient occlusion reads a copy of the
  depth that the scene's draws write and resolve, since SDL_GPU cannot sample
  a multisampled depth.
- SDL_GPU has no geometry shaders or occlusion queries. Wide and antialiased
  lines are expanded on the CPU, a draw's coverage probe rasterizes on the
  CPU, and the glare fade's visibility tests count passing samples with an
  additive pass. The presenter tests check all three against the Direct3D 11
  results.
- Metal samplers have no LOD bias, so on macOS the shader adds each
  sampler's bias. Vulkan applies it in the sampler, as Direct3D 11 does.
- Depth is 32-bit float with 8-bit stencil, as Apple and AMD GPUs lack D24S8.
- The I3DL2 reverb is FAudio's reimplementation of XAudio2's reverb
  (`recomp-runtime/audio_reverb.cpp`).
- `RECOMP_D3D_PRESENT_LOG` is a Direct3D 11 feature. `RECOMP_D3D_VRR` needs
  the immediate present mode; without it the game logs `vrr unsupported` and
  keeps vsync.
- `RECOMP_D3D_FRAMEGEN=1` is an experimental option of the Windows runners,
  Direct3D 11 and Vulkan. The **Frame rate: Display** row on the Windows
  launcher's (`Launcher.exe`) VIDEO SETTINGS page and in the game's PC
  SETTINGS sets it at the next launch. Both save the choice, so when the game
  starts through the launcher or `run_game.py`, the saved Frame rate sets the
  variable and takes priority over one you set by hand. On a display of
  120 Hz, 240 Hz or another whole multiple of 60 Hz,
  it presents k = refresh / 60 pictures per guest frame on VSYNC: k - 1
  generated frames between the last two real frames, then the newer real
  frame. With **VRR: On** (Direct3D 11), any other rate gets
  k = floor((refresh - 3) / 60) timed slots. It adds input delay: the newer
  real frame is shown at the last slot, (k - 1) / (60 k) s after it arrives
  (about 8.3 ms at k = 2, 11.1 ms at k = 3, 12.5 ms at k = 4), plus the GPU
  time of its passes. Vulkan leaves it off with VRR on and logs
  `framegen unsupported: VRR is on`. It is off while the window is hidden or minimized, in
  an unpaced or fast-forwarded run, under the frame clock (netplay and
  synctest) and under immediate present. Any other display, and macOS and
  Linux, log `framegen unsupported` and run as before.
  `RECOMP_D3D_FRAMEGEN=flow` shows the estimated motion instead, and
  `RECOMP_PERF_COUNTER=1` logs a `recomp framegen` line each second.
  [Frame generation](frame-generation.md) describes how it works, its
  latency, limits and debugging.
- `RECOMP_D3D_FRAMEGEN_CAPTURE=<folder>`, with frame generation on in the
  Vulkan renderer, writes what it gets for each real frame into the folder,
  for `recomp_d3d_framegen_replay` to render offline. The frames are game
  output: keep captures under `private/`. See
  [Frame generation](frame-generation.md#debugging-and-evaluation).
- `RECOMP_AUDIO_CAPTURE` records SDL's dry mix as a float WAV and does not
  stop after 60 seconds.
- `RECOMP_HEADLESS=1` hides the window, for scripted runs.

## Runtime tests

```bash
cmake -S recomp-runtime -B build/recomp-runtime -G Ninja
cmake --build build/recomp-runtime
ctest --test-dir build/recomp-runtime --output-on-failure
```

These build test executables, not the game runner, and need no game files.
The presenter test renders on the GPU; on a Linux machine without one, set
`SDL_VIDEO_DRIVER=offscreen` and install Mesa's lavapipe.
