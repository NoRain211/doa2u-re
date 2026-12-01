<div align="center">

<img src="https://github.com/NoRain211/doa2u-re/releases/download/readme-media/doa2u-logo.png" alt="Dead or Alive 2 Ultimate logo" width="420">

# DOA2U Native PC Port

**A native Windows, macOS and Linux port of _Dead or Alive 2 Ultimate_ (Xbox), built by static recompilation, with the goal of rewriting it into readable source. Now with Xbox Live over rollback netcode.**

[![Latest release](https://img.shields.io/github/v/release/NoRain211/doa2u-re?label=alpha)](https://github.com/NoRain211/doa2u-re/releases/latest)
[![CI](https://github.com/NoRain211/doa2u-re/actions/workflows/public-ci.yml/badge.svg)](https://github.com/NoRain211/doa2u-re/actions/workflows/public-ci.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)
![Platform: Windows | macOS | Linux](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-0078D6)

[Download](https://github.com/NoRain211/doa2u-re/releases/latest) ·
[Features](#features) ·
[Bring-up notes](docs/bring-up.md) ·
[Report a bug](https://github.com/NoRain211/doa2u-re/issues)

Sister projects: [DOA3](https://github.com/NoRain211/doa3-re) ·
[DOAXBV](https://github.com/NoRain211/doaxbv-re)

<a href="https://discord.gg/56TGGxZnE3"><img src="https://img.shields.io/badge/Join%20the%20Discord-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join the Discord" height="30"></a>

[![Support me on Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/norainsrecomps)

</div>

> [!IMPORTANT]
> This project ships **no game files**. You need your own legally obtained copy
> of _Dead or Alive Ultimate_ (Xbox, USA), Disc 2. It is not affiliated with or
> endorsed by the game's rights holders.

## About

The DOA2 game executable on Ultimate's second disc is lifted to C with a
static recompiler, then linked against a hand-written runtime that replaces
the Xbox kernel imports and the game's Direct3D 8, DirectSound and input
libraries (XDK build 5849) with native Windows equivalents: Direct3D 11 or
Vulkan, XAudio2 and SDL3. On macOS and Linux the same runtime renders through SDL_GPU
(Metal or Vulkan) and plays through SDL3 audio. The rest of the game still runs
as generated code. The plan
is to replace game logic with readable, hand-written source while the game
keeps running.

## Features

- **The whole game, recompiled.** Boot, menus, character select, Story,
  Watch and the attract demo run on the original game code, lifted to C.
- **macOS and Linux.** Native Metal and Vulkan builds through SDL_GPU, for
  Apple Silicon and Intel Macs, Linux PCs and the Steam Deck, from the same
  lifted program and HLSL shaders as Windows. A gamepad settings screen works
  in Steam Game Mode. See [building on macOS and Linux](docs/building.md).
- **Native renderer.** Direct3D 11, Direct3D 12 or Vulkan through SDL_GPU, at 480p to 4K, the game's own 16:9
  widescreen camera and menus (the 3D view also widened to 16:10, 21:9 or 32:9,
  the HUD and menus kept 16:9), MSAA up to 32x (8x on Vulkan and Direct3D 12),
  SMAA Ultra, AMD FidelityFX CAS sharpening and an opt-in screen-space ambient
  occlusion pass. Water reflections render at the output resolution; bloom and
  lighting follow the game's own passes.
- **Xbox-like pacing.** Frames flip on the next refresh as on the Xbox, at
  60 fps, including heavy rain-stage fights at 4K. **VRR: On** is for G-SYNC
  or FreeSync displays and tears on fixed-refresh ones; it is not yet verified
  on a VRR monitor. **Frame rate: Display** fills a screen at any multiple of
  60 Hz from 120 Hz with generated frames, and other rates with VRR on
  Direct3D 11. It is experimental and off by default, because it adds about 8
  to 15 ms of input delay, which matters in a fighting game; online play turns
  it off. See [frame generation](docs/frame-generation.md).
- **Audio and movies.** Music and voices through XAudio2, with 3D voices
  through the game's HRTF tables and I3DL2 reverb, in stereo or the game's
  own 5.1 surround mix. The intro and story movies play.
- **Controllers.** Xbox, PlayStation and other SDL3 controllers, and the
  keyboard for player 1.
- **Free camera.** Take the game's camera in fights and cutscenes and fly it
  anywhere, freeze the scene, hide the HUD and save screenshots. Turn it on in
  the launcher; see [free camera](docs/free-camera.md).
- **Launcher.** `Launcher.exe` picks resolution, anti-aliasing, sharpening,
  ambient occlusion, widescreen, the renderer, VRR, an optional intro-movie
  skip, 5.1 surround, the unlock setting, random CPU costumes, the free camera
  and the staff-roll dedication card, and remembers them. `DOA2U.exe` plays with the same choices. On release
  ZIPs after 0.1.10, the settings launcher on each platform can check GitHub
  for a newer release and install it from its **UPDATE** page; **Check At
  Start** turns the start-up check off.
- **PC Settings in the game.** The main menu has a **PC SETTINGS** entry
  beside **JUKEBOX** and **QUIT GAME**. It opens a page drawn and translated
  like the game's option pages: **Display**, **Graphics**, **Audio**,
  **Gameplay**, **HUD** and **Controllers** are listed on the left, and the selected
  category's settings are on the right (A or right goes into them, B comes
  back). **Display Mode**, **Unlocks**, **CPU Costumes**, **Free Camera**,
  **Dedication**, **Life Bar**, **Fight HUD**, **Hit Voices** and
  **KO Replay** change at once, and so do **Resolution**, **MSAA**,
  **SMAA**, **Sharpening** and **Ambient Occlusion**, on any renderer; the
  others say they apply the next time the game starts. Leaving the page saves them for the launcher too.
  **Controllers** only shows which controller is on each player: **P1** is
  the keyboard until a controller takes it, and the others read **None**
  until one is plugged in. It follows pads being plugged in and removed.
- **Combo damage and critical stun.** Outside Sparring, the combo's damage
  shows under the game's own hit counter, and while a fighter is in a
  critical stun their life bar darkens the damage left before the stun
  breaks, as Sparring's bar does. **Fight HUD** picks **Both**, **Damage**,
  **Stun Meter** or **Original** (the base game's HUD), online too; neither
  addition changes the fight's state or timing.
- **Life bar colour.** PC SETTINGS' **Life Bar** row picks the life bars'
  colour from 16, at once, or **Custom**: any colour, set as
  `"lifeBarCustom": "RRGGBB"` in `private\launcher.json`.
- **Hit voices.** DOA2U's fighters are silent when hit; with your own copy
  of Dead or Alive 4, drop its ISO on the launcher (or choose it with
  **Import DOA4 Voices** on its **AUDIO** page): it imports the disc's music for
  the Jukebox, then the voices, and turns Hit Voices on. No extraction is
  needed; on Windows it fetches the ffmpeg it needs the first time. By hand,
  `python tools/import_doa4_voices.py <DOA4 ISO, extracted disc or snd.afs>`
  decodes every voice clip of all 15 fighters into
  `private\doa4-voice-all\<fighter>` and fills each fighter's `selections`
  folder from `tools\doa4_voice_selections.json`, a mapping of which DOA4
  clip plays for what (it holds no audio), so every install gets the same
  hit voices from its own disc. To pick your own, put clips in that
  fighter's `selections` folder (the importer never overwrites one that has
  clips), named `..._HIT_LV1_01.wav`, `_HIT_LV2_`,
  `_HIT_LV3_` (light, medium and heavy hits) and `..._KO_01.wav`, and the game
  plays them: grunts follow the damage taken (a heavy hit always, a combo
  once or twice), at least 0.7 seconds apart, and a KO always cries, in the
  KO replay too. Fighters without a `selections` folder stay
  silent. **VoiceEditor.exe** (built from `tools\voice_editor.cs` beside the
  launchers) does this for you: pick a fighter, add up to 16 clips to each of its light,
  medium, heavy and KO lists from any WAV, play them, and tune how often
  they play; a running game picks up changes within a second. Its **Save
  mapping** button (or the importer's `--save-selections`) writes your picks
  back into the mapping file to share them. Hits are
  graded by the move's base damage, before combo scaling. It needs an
  ffmpeg with XMA support; on Windows the importers and the build fetch one into `tools\ffmpeg`. PC SETTINGS' **Hit Voices**
  row sets them Off, Quiet, Normal or Loud. Online each player's own row
  applies; a rollback's re-run frames stay silent, so a hit is voiced once.
- **Dynamic KO replay.** PC SETTINGS' **KO Replay** row: with **Dynamic**
  (the default), a few frames after the KO hit the fight stands still and
  the game's own multi-angle replay, which DOA2U otherwise keeps for a human
  winner's few special moves, shows the hit three times from three cameras,
  the last at 85% speed, as Tekken Tag Tournament does; then the fall plays
  out live and the round moves on. KOs by the stage (hazards, fences,
  falls into another area) get no replay at all. **Original** keeps DOA2U's
  own replays.
  Off while logged on to DOA ONLINE.
- **Quit Game.** The main menu ends with a **QUIT GAME** entry, lettered and
  drawn like the game's own, that asks before it closes the game.
- **Jukebox.** A **JUKEBOX** entry before Quit Game, with its own picture,
  opens a page of the game's own Options menu with the game's music:
  DOA2U's own 50 tracks from the disc, and the soundtracks of Dead or Alive 3
  and Dead or Alive 4 from your own discs. **Album** and **Track** choose a
  track (left and right) and A plays or stops it; **Play Mode** is Repeat
  One, Play All or Shuffle (which move on after two loops, fading out).
  **Assign To** chooses any of the game's music (a fighter's theme, its
  remix, Character Select, the endings and so on) and A gives it the chosen
  track, from the next time that music starts; **Assigned** shows what it
  plays, and A there puts its own track back. Assignments are kept in
  `jukebox\assignments.txt`. The game's own sound is muted while a
  track plays; leaving the page returns to the main menu. Online the game
  plays its own music. To add an album, choose **Import Disc** on the
  launcher's **JUKEBOX** page, or drop the ISO on the launcher (a DOA3 or DOA4
  disc is imported; any other disc is used as the game's disc and built), or
  run `python tools/import_soundtrack.py <ISO or extracted folder>`. DOA3's
  tracks are copied as they are; DOA4's are decoded with ffmpeg (on Windows the
  import fetches one into `tools\ffmpeg`) and encoded as ADX with their loops by
  `recomp_adx_encode` from the game's build, so build the game first. Albums
  go to a `jukebox` folder beside the launcher (`jukebox\<album>`), with the
  music of each disc's movies (opening, endings, logos) taken out of the SFD
  files in its movie folders as well; the build adds DOA2U's own movies' music
  as **DOA2U-MOVIES**, and the **DOA1U** album is the Dead or Alive Ultimate
  music on DOA2U's disc (`DOA1\Sound`, from the music list in `Doa1.xbe`).
  **JukeboxEditor.exe** (**Edit Tracks** on the launcher's **JUKEBOX** page;
  built from `tools\jukebox_editor.cs`) lists every album, plays a preview of
  any track, renames tracks and albums and picks what each of the game's music
  plays. To rename tracks by hand, open `jukebox\<album>\names.txt`
  (`jukebox\doa2u` for the game's own music): each line is `file = name`, and
  `album = ...` names the album. The game lists every track there when it
  starts, reads the names at start, and keeps them when you import again.
- **Mods.** Files in a `mods` folder beside the launcher replace the
  game's files without touching the disc. Each folder in it is a mod that
  mirrors the disc: `mods\<mod>\DOA2\<file>.sfd` replaces a whole file,
  and a folder named after one of the game's archives replaces single
  entries in it, by their name in the archive or their number:
  `mods\<mod>\DOA2\<archive>.afs\<entry>.adx` (or `<number>.adx`). An entry
  can be a plain WAV (8 to 32-bit PCM, mono or stereo, any
  rate): it is encoded to ADX once and kept in `mods\.cache`, and loops
  where its `smpl` chunk says or, if the track it replaces looped, over the
  whole song. Mods load by folder name, or in the order `mods\order.txt`
  lists them, and a later mod's file wins; a folder whose name starts with
  `_` is off. The game's log (`private\play-logs`) lists every mod and file
  it serves. Netplay only pairs players whose mods are the same.
- **Custom textures.** A `textures` folder beside the launcher changes how the
  game's textures look without rebuilding it: an image in
  `textures\replacement` named like `256x256_90b9f6d015002a1c_DXT1.png` (or
  `.dds`) replaces the texture with that key at any resolution, and a pack made
  for DOA2U-XBERecomp works here too. **Texture Dump: PNG** (or **DDS**) on
  the launcher's **GAMEPLAY** page, or `RECOMP_TEXTURE_DUMP=png` (or `dds`),
  writes each texture once to `textures\dumps` to edit. A8 and V8U8 textures
  are left as the game draws them.
- **Sharper menus.** Both renderers redraw the game's 32-bit 2D art (menus,
  fonts, the HUD) at four times its size with xBRZ the first time each piece is
  shown, so it stays smooth at high resolutions; the Vulkan renderer also
  redraws 8-bit alpha art, which Direct3D 11 samples differently and leaves
  as-is. `RECOMP_UI_UPSCALE=0` turns it off.
- **Saves.** Your profile and unlocks save to `private\play-disc`; every
  character and costume is offered unless you choose **Earn** on the
  launcher's **GAMEPLAY** page. Your profile only ever saves what you have
  earned, so choosing **Earn** later gives it back as it was. The game's soft reset
  (Start + Back + both triggers) restarts it.
- **Built from your disc.** `Launcher.exe` lifts the game from your ISO and
  refuses any executable other than the one the developers tested.

## Status

> [!WARNING]
> **0.5.0 is bring-up software.** Story, Watch and the attract demo play
> in development runs on every stage, but many modes and characters have not
> been tried. A draw the port cannot render yet stops the game with a message
> in the log.

| Area | State |
| --- | --- |
| Boot, menus, attract demo, character select | Working |
| Stages | Every stage played |
| Story endings | Every ending, its credits and epilogue play |
| Story, Ayane and Gen Fu | Stages 1-6 cleared without a stop in scripted runs; the Tengu fight was lost each time |
| Watch | Fights played, including Kasumi vs Lei Fang on The Burai Zenin at 4K and 60 fps |
| Other characters, Versus, Tag, Survival, Time Attack, Sparring | Not yet played through |
| Tengu's stage, The Miyama | In Stage Select, before Random, outside offline Tag, and in Live Tag and Team Battle; played in Sparring only, other modes and Live not yet played through |
| Every character and costume | Unlocked by default (the launcher's **Earn** option leaves them to play); profiles save only what was earned |
| Native 16:9 widescreen, 16:10, 21:9 and 32:9, up to 4K, MSAA up to 32x, SMAA Ultra | Working, chosen in the launcher; 32:9 tried only in the attract demo and Story character select, on Direct3D 11 and Vulkan |
| Vulkan renderer on Windows | Working, chosen in the launcher; not yet tested on AMD; MSAA stops at 8x |
| Direct3D 12 renderer on Windows | New, chosen in the launcher; SDL_GPU's presenter tests pass on one NVIDIA GPU; not yet played through; MSAA stops at 8x |
| CAS sharpening | New, chosen in the launcher or PC SETTINGS; seen on the title screen on Direct3D 11 and Vulkan, and the presenter tests pass on Direct3D 12 too; not yet played through or tried on Metal |
| Ambient occlusion | New and off by default, chosen in the launcher or PC SETTINGS; darkens creases and contact areas of the 3D scene only, never the HUD, menus or effects drawn after it. Seen in the attract demo on Direct3D 11, and the presenter tests pass on Vulkan and Direct3D 12 too; not yet played through or tried on Metal |
| Audio, including 3D voices and reverb | Working |
| Intro and story movies | Play; the launcher can skip the intro ones |
| Xbox and other SDL3 controllers, keyboard | Working; keyboard drives player 1 |
| Free camera, scene freeze, screenshots | Working in the attract demo on macOS; a frozen stage's leaves and branches still move |
| Xbox Live menus | On by default: the game's own Live pages run on the matchmaker, with rollback fights; logging on switches the run to online mode and back. `RECOMP_LIVE=0` turns it off, and the pages then report no account, where **Yes** quits to the desktop in place of the Dashboard. Test build ([Xbox Live](docs/xbox-live.md)) |
| Hand-written game logic | Not started; the game runs as generated code |
| macOS and Linux | Boot, menus and the attract demo render at 60 fps through Metal and Vulkan, with MSAA up to 8x and SMAA ([building](docs/building.md)) |

**Known issues:** a demanding moment on The Burai Zenin can still drop a
single frame, and the safari stage's water leaves a gap between the
elephants' reflections. The game's bloom glows
around bright surfaces as on the Xbox, which reads more strongly on a sharp
4K image.

## Play the alpha

On macOS and Linux, including the Steam Deck, follow
[building on macOS and Linux](docs/building.md) instead.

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

1. Download the ZIP from the
   [latest release](https://github.com/NoRain211/doa2u-re/releases/latest) and
   extract it into a new folder with a short path, such as `C:\DOA2U`.
2. Open `Launcher.exe` and drag your Disc 2 ISO onto it (or choose it on the
   **GAME** page); the build starts at once. Wait for **Build complete**
   (about 10 minutes). The build stops unless it reproduces the exact program
   the developers tested.
3. Pick resolution, MSAA, SMAA, sharpening, widescreen, the renderer, VRR, the
   frame rate and the intro skip on **VIDEO**, stereo or 5.1 on **AUDIO** and
   **Earn** on **GAMEPLAY** to leave unlocks to play, then choose **Start Game** on the
   **GAME** page. A controller, the keyboard or the mouse all work. Your
   choices are remembered, and `DOA2U.exe` plays with them later.

The first launch copies about 700 MB of the game's disc archives into its
hard-disk cache, which takes a few seconds. Saves and the cache
live in `private\play-disc`. The package contains tools and source, never a
prebuilt runner or game data. GitHub's automatic source archives lack the
pinned lifter and extractor; use the release ZIP.

**Controls:** the first connected controller, or the keyboard for player 1:
arrows are the D-pad, Enter is Start, Backspace is Back, Z/X are A/B, A/S are
X/Y, Q/W are White/Black and E/R are the triggers. F3 turns on, or off again,
a readout of the frame rate, the average frame time and the slowest frame of
the last second; it starts off. F11 or Alt+Enter switches between a window and
fullscreen, borderless or exclusive as **Display Mode** in the game's **PC
SETTINGS** page chooses.

To rebind, open **Options**, **Controller**, **Rebind**. This opens the game's
Button Config screen with **Keyboard**, **All Controllers** and each
connected controller, by name, in its left list. (With four controllers the
six entries scroll as the cursor passes the last row.) Choose one, pick a button's plate, press A, then press the new key or
controller button on that device; a press on the keyboard (for a controller)
or on a controller (for the keyboard) cancels. The key or button
swaps with the Xbox button that had it. Left/Right turns the plates to Up,
Down, Left, Right, Start and Back. **Default** restores that device's
defaults, B goes back, and leaving the screen saves. A controller's
buttons belong to its model, so two pads of one model share them, they come
back when it is plugged in again, and they change at once. **All Controllers**
edits the shared buttons, which every model you have not rebound uses; there,
a press on any controller sets the button, and **Default** puts the shared
buttons back to the built-in ones. **Default** on a single controller drops
its own buttons, so it uses the shared ones again.

Rebind saves to `private/keyboard.json` and `private/controller.json`, which
you can also write by hand with the buttons to change, for example
`{"a": "Space", "b": "Ctrl", "start": "Tab"}` or `{"a": "LB", "white": "A"}`.
The buttons in `controller.json` are the shared ones, for controllers of a
model with none of its own. A model's own are under `"controllers"`, keyed
by its vendor and product ids in lower-case hex (or `guid:` and SDL's GUID for
a pad that reports neither), which the session log shows
when the pad is plugged in (`gamepad 'Xbox One Controller' (045e:02ff)`):
`{"a": "LB", "controllers": {"054c:0ce6": {"a": "B", "b": "A"}}}`. A button a
model's entry leaves out has the shared one. Older files, with the shared
buttons alone, work as they are.
Buttons are up, down, left, right, start, back, a, b, x, y, white, black,
ltrig and rtrig; keys are A-Z, 0-9, F1-F9, F12, Up, Down, Left, Right, Enter,
Backspace, Space, Tab, Shift, Ctrl and Esc; controller buttons are A, B, X and
Y (by position, so Cross is A), Back, Start, LB, RB, LT, RT, LS, RS, Up, Down,
Left, Right, Misc, P1-P4 and Touchpad. Buttons you leave out keep their keys,
except that a key you give to one button leaves the button that had it. F10
is a Windows system key, and F11 and Alt+Enter are reserved for fullscreen, so
none of them can be bound. The game reads both files when it starts; an
entry it cannot use is named in the session log and skipped. F3 keeps its
readout and, with the free camera turned on, F1, F12 and P keep their jobs,
so a button bound to one of those does both. The free camera's own keys stay
fixed, and while it flies the keyboard is the camera's.

Offline, hold Back for two seconds to quit to the desktop: A quits, B keeps
playing.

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

<!-- function-status-grid:start -->
| Area | Named | Decompiled | Bound / tested | Total | Progress |
| --- | ---: | ---: | ---: | ---: | ---: |
| Game | 157 | 67 | 31 | 255 | 38% |
| CRI middleware | 15 | 1 | 17 | 33 | 55% |
| SDK / CRT | 138 | 131 | 5 | 274 | 50% |
| Untagged | 521 | 132 | 1 | 654 | 20% |
| **Total** | **831** | **331** | **54** | **1,216** | **32%** |
<!-- function-status-grid:end -->

Statuses are exclusive; progress counts decompiled, bound and tested. The
exporter rewrites this table from `function_status.json` after each refresh.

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
python tools/run_game.py --play --resolution 2160 --widescreen --msaa 32 --smaa --sharpen medium --ao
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
they stay as the game drew them, and it is off by default. Unsupported MSAA counts fall back to the
highest count the GPU supports. **Display Mode** in the game's **PC SETTINGS**
page chooses a window, borderless fullscreen over its monitor, or exclusive
fullscreen at the monitor's mode, and applies at once. Options passed to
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
python tools/package_test.py 0.5.0
python tools/package_test.py 0.5.0 --platform macos
python tools/package_test.py 0.5.0 --platform linux
```

It zips the files of committed HEAD that building and playing on that platform
need, the pinned lifter's lift and licenses, and the photo from
`private/release-assets/`. The Windows launchers embed `private/launcher-icon.ico`,
the macOS and Linux ZIPs carry `private/launcher-icon.png`, and packaging stops
without the one it needs. Developer notes, tests outside the build and other
platforms' launchers and backends stay out; `tools/package_test.py` lists them.
The Windows ZIP adds extract-xiso and its license
with [test-release.md](docs/test-release.md) as `README.txt`; the macOS and
Linux ZIPs use [test-release-macos.md](docs/test-release-macos.md) and
[test-release-linux.md](docs/test-release-linux.md).
Each ZIP gets a `<zip>.sha256.json` beside it listing every file's SHA-256;
upload it with the ZIP. The updater checks it against GitHub's digest so it can
fetch only changed files; without it, updates download the whole ZIP.

## Repository layout

| Path | Contents |
| --- | --- |
| [`recomp-runtime/`](recomp-runtime) | Runtime, kernel and input adapters, audio, D3D8 replacements, D3D11 and SDL_GPU presenters, tests |
| [`xbe/`](xbe) | XBE parsing and hashing |
| [`tools/`](tools) | Disc import, build, launcher, packaging and export checks; pinned lifter submodule |
| [`docs/`](docs) | Bring-up notes, reuse provenance, decisions and the release README |
| `private/` | Ignored local game inputs, generated output and run evidence |

## Contributing

Translation defects are fixed in the
[lifter](https://github.com/NoRain211/xboxrecomp) and regenerated; generated
game C is never patched by hand. Read [bring-up](docs/bring-up.md) and
[reuse](docs/reuse.md) before changing an adapter.

When [reporting a bug](https://github.com/NoRain211/doa2u-re/issues), say
what you did and what happened, and copy the `recomp stop` or crash lines
from the end of the newest log in `private\play-logs` (or the error from the
newest `private\build-logs` folder). Logs show your home folder and user name
as `~`; remove any other private paths, and never upload
game binaries, generated game C, assets, extracted filenames, saves or whole
logs.

## AI assistance

This project uses large language models and AI coding agents extensively for
code, reverse-engineering analysis, debugging, tests and documentation. Their
output can contain mistakes; changes are reviewed and tested, and unverified
behavior is tracked as such.

## License

Original code and documentation are licensed under
[GPL-3.0-or-later](LICENSE); see also [NOTICE](NOTICE). Third-party components
keep their own licenses. The license grants no rights to the game or its assets.
