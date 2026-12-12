# Features and status

Everything the native PC port adds or changes, in detail. See the
[README](../README.md) for the short version and quick-start steps.

## Contents

- [Platforms and setup](#platforms-and-setup)
- [Graphics and performance](#graphics-and-performance)
- [Online play (DOA ONLINE)](#online-play-doa-online)
- [Gameplay and menus](#gameplay-and-menus)
- [Training and fight HUD](#training-and-fight-hud)
- [Free camera and photo mode](#free-camera-and-photo-mode)
- [Audio, Jukebox and hit voices](#audio-jukebox-and-hit-voices)
- [Launcher and PC Settings](#launcher-and-pc-settings)
- [Mods, custom textures and prompts](#mods-custom-textures-and-prompts)
- [Controls and rebinding](#controls-and-rebinding)
- [Status and known issues](#status-and-known-issues)

---

## Platforms and setup

- **Built from your own disc.** The port ships no game files. You supply your
  own _Dead or Alive Ultimate_ (Xbox, USA) Disc 2 ISO, which the builder checks
  against the verified executable SHA-256 before lifting and compiling it.
- **Windows, macOS, Linux and Steam Deck.** All platforms run the same lifted
  program and shared HLSL shaders:
  - **Windows:** Direct3D 11 (default), plus Vulkan and Direct3D 12 via
    SDL_GPU; XAudio2 audio.
  - **macOS:** Metal via SDL_GPU on Apple Silicon and Intel Macs; SDL3
    (CoreAudio) audio.
  - **Linux and Steam Deck:** Vulkan via SDL_GPU; SDL3 (PipeWire, PulseAudio or
    ALSA) audio, with a gamepad-friendly launcher that works in Steam Game Mode.
    See [building on macOS and Linux](building.md).
- **Saves and soft reset.** Profiles, saves and the disc cache stay in
  `private/play-disc`. Holding **Start + Back + LT + RT** performs the Xbox
  soft reset.

---

## Graphics and performance

### Resolution and aspect ratio

- **480p to 4K** internal rendering (`480p`, `720p`, `1080p`, `1440p`, `4K`).
  Water reflections render at the output resolution; bloom and lighting follow
  the game's own passes.
- **Native widescreen and ultrawide.** Choose `4:3`, `16:9` (the game's native
  widescreen camera and menus), `16:10`, `21:9` (matches a 21:9 primary
  monitor, otherwise `64:27`), or `32:9`. In ultrawide and `16:10`, the 3D view
  widens to fill the screen while 2D menus and HUD keep their `16:9`
  proportions in the center.

### Anti-aliasing, post-processing and lighting

- **MSAA:** `Off`, `2x`, `4x` or `8x` (falls back to the GPU's highest
  supported sample count; Apple GPUs cap at `4x`).
- **SMAA Ultra:** Post-process anti-aliasing applied after MSAA.
- **Sharpening:** AMD FidelityFX CAS (`Off`, `Low`, `Medium`, `High`), applied
  after anti-aliasing.
- **Ambient Occlusion (opt-in):** Screen-space ambient occlusion that darkens
  creases and contact areas of the 3D scene before HUD, menus and screen
  effects draw.
- **Per-pixel lighting (opt-in):** **Lighting: Per-pixel** smooths fighter and
  stage lighting; **Original** keeps Xbox vertex lighting.
- **Sharper 2D art (xBRZ):** Both renderers asynchronously upscale 32-bit 2D
  UI textures (menus, fonts, HUD) 4x with xBRZ on first sight (a piece shows at
  its original size for a few frames while it scales). Vulkan also upscales
  8-bit alpha art. Set `RECOMP_UI_UPSCALE=0` to disable.
- **Windows HDR (Vulkan):** On a Windows HDR display, Vulkan presents through
  an scRGB swapchain at the window's SDR white level so it composes like
  Direct3D 11 and 12. Set `RECOMP_D3D_HDR=0` to disable.

### Frame pacing, VRR and high-FPS interpolation

- **Xbox-like 60 fps pacing.** Frames flip on the next refresh as on the Xbox,
  holding 60 fps even on heavy rain stages at 4K.
- **VRR (`Off` / `On`).** Intended for G-SYNC and FreeSync displays; causes
  tearing on fixed-refresh displays.
- **High-FPS interpolation (`60` / `120` / `180` / `240` fps).** Off at `60`.
  Higher rates render interpolated sub-frames in the presenter (cameras, rigid
  and skinned transforms, CPU-deformed cloth and hair vertices, programmable
  vertex shaders and sliding 2D menus) while keeping guest simulation locked at
  60 Hz so rollback netplay stays deterministic.
- **Shader precompilation.** The build precompiles boot shaders into
  `private/shader-cache` so first launch does not stutter during play.

---

## Online play (DOA ONLINE)

Online play uses the game's own **DOA ONLINE** menus against the project's
matchmaker, with rollback netcode replacing the Xbox lockstep during fights.
Live is enabled by default; set `RECOMP_LIVE=0` to turn it off (the Live pages
then report no account, and choosing **Yes** quits to desktop instead of the
Xbox Dashboard). See [Xbox Live](xbox-live.md) and
[rollback netcode](rollback-netcode.md) for full details.

### Rollback netcode and matchmaking

- **Seamless online/offline switching.** Logging on switches to online mode
  (frame-locked clock, synchronous disc reads, offline-only extras disabled);
  logging off restores offline settings automatically.
- **P2P with fast relay fallback.** Peers attempt direct UDP hole punching
  (including dual-stack IPv6 and LAN endpoint punching), fall back to the
  matchmaker relay after 1.5 s if blocked, and keep probing in the background
  to upgrade seamlessly to direct P2P.
- **Adaptive sync and QoS.** Rollback fights use 16-frame sub-frame micro-slew
  sync and measure round-trip time and packet loss on paired peers (plus
  matchmaker-relayed `SEARCH_QOS` for lobby listings).
- **Accounts and pairing.** First launch generates a local Ed25519 identity in
  `.recomp-storage/live-identity.bin` (keep it private and backed up). Builds
  pair on Git tree IDs and deterministic mod digests so mismatched builds or
  mods never desync each other.

### DOA TV (slotless live spectating)

Watch any public lobby (open or full) without occupying one of the lobby's 8
player slots; private and invite-only lobbies remain hidden and unspectatable.

- **Entry points:** Open the native **DOA TV** icon on the DOA ONLINE carousel
  (2x3 match-box browser sorted with active fights first), or press
  **RB / Black** on the DOA ONLINE menu, OptiMatch / Quick Match results, or a
  spectating friend on the Friends list.
- **On-demand fan-out:** Zero extra bandwidth when nobody is watching. With
  1–16 viewers, one active fighter uploads the game's native spectator stream
  to the matchmaker, which fans it out with automatic failover to the other
  fighter. Viewers never see players' IP addresses until they join.
- **Watching controls:** **Back** toggles the watching HUD, **LB / RB**
  channel-surfs between lobbies, **B** returns to the browser, and **A** joins
  the lobby (arming *Join after this match* mid-fight, or entering a
  first-come-first-served waitlist on full lobbies with a 10 s reserved slot
  prompt). Non-host players in a lobby can press **RB / Black** to step back to
  spectating between fights (or after the current match).

### Voice chat and Voice Mask

- **48 kHz Opus voice.** Between current builds, voice automatically upgrades
  from the game's 8 kHz XHV codec to 48 kHz Opus (20 ms VOIP frames, 24 kb/s,
  DTX, in-band FEC, jitter buffer and packet-loss concealment) while still
  respecting the game's talker lists, mute list and talk icons. Older builds
  (or `RECOMP_VOICE_CODEC=xhv`) fall back to the game's native XHV voice.
- **Host Voice Mask.** The game's Voice Mask presets and `CUSTOM` settings are
  applied on the host vocoder, with live loopback preview on the voice settings
  pages.
- **Controls and settings:** **PC Settings > Audio > Voice Chat** chooses
  `Muted` (default: hear others, mic closed until you unmute, so Bluetooth
  headsets keep full-quality audio), `On` (mic
  unmuted), or `Off` (disables communicator and mic). Press **F7** anytime to
  mute or unmute your microphone. Environment overrides: `RECOMP_VOICE=0|1`,
  `RECOMP_VOICE_MIC=<name>` and `RECOMP_VOICE_VOLUME=<0-200>`.

### Session text chat

- Press **T** in a Live session (lobby, fight or spectating) to send a message
  (`Enter` sends, `Esc` cancels).
- Press **F8** to hide or show the chat overlay.
- Chat lives in host memory only (cannot desync rollback) and runs through a
  word-aware slur filter on both client and matchmaker.

### Netplay stats and input delay

- **Netplay Stats** (**PC Settings > HUD**, off by default): Displays a
  native-resolution translucent telemetry card in the bottom-right corner
  (lifting above the Frame Data bar when both are on) showing connection LED,
  route pill (`P2P`, `RELAY` or `TEST`), `STALL` alert badge, 4-bar quality
  meter, ping and jitter, active input delay and rollback window (or
  `LOCKSTEP`), last and 1-second peak rollback depth, and a 6-second rolling
  sparkline ([details](rollback-netcode.md#netplay-stats)).
- **Input Delay** (**PC Settings > HUD**): `Auto` (adapts to ping) or fixed
  `0 F` to `8 F` (saved as `netplayDelay` in `private/launcher.json`, unless
  `RECOMP_ROLLBACK_DELAY` is set). Applies on the next match without
  restarting.

---

## Gameplay and menus

- **XMB-style main menu.** The main menu carousel is organized into compact
  categories — **STORY**, **VERSUS**, **BATTLE**, **DOA ONLINE**, **SETTINGS**,
  **BONUS**, and **QUIT GAME** — where **Up / Down** picks sub-modes:
  - **BATTLE:** Time Attack, Survival, Tag Battle, Team Battle, Sparring
  - **SETTINGS:** Settings, **PC Settings**, User Profile
  - **BONUS:** Watch, Replay, Ranking, Collection, CG Gallery, **Jukebox**
    (offline), Booster
  - **QUIT GAME:** Closes the game immediately.
- **Versus against the CPU (1 controller).** Normal Versus can be played solo
  against the CPU using a single controller (at the CPU difficulty from
  Options). Tag Versus still requires two controllers.
- **Stage Select additions and alternate variants.**
  - **Tengu's stage (The Miyama)** is selectable before **Random** (outside
    offline Tag, and in Live Tag / Team Battle). Press **Up / Down** on it to
    cycle its four working stage variants.
  - **Offline stage variant cycling:** Press **Up / Down** on **The Aerial
    Gardens** (day / night), **The Great Opera** (fire / calm) or **The White
    Storm** (clear / snowing).
  - **Default to Random:** Stage Select starts on **Random** in all modes
    unless **Remember Picks** restores a previous offline pick.
- **Unlocks without touching your save.** **Unlocks: Everything** (default)
  offers every character, costume and mode while your profile only saves what
  you genuinely earn. Switching to **Earn** returns to your earned progress.
- **CPU Costumes (`Default` / `Random`).** Offline, **Random** dresses CPU
  fighters in any unlocked costume.
- **Remember Picks (`Off` / `On`).** Offline, starts Character Select on each
  controller's last confirmed character and costume, and Stage Select on the
  last confirmed stage (stored in `private/last-picks.json`; ignores costumes
  the profile has not earned).
- **Dynamic KO Replay (`Dynamic` / `Original`).** **Dynamic** (default) freezes
  briefly after a KO hit and plays the game's multi-angle replay three times
  from three cameras (the third at 85% speed) before playing out the fall live.
  Stage-hazard and fall KOs skip the replay. Disabled online.
- **Intro Movies & Dedication Card.** Optionally skip startup intro movies and
  show or hide the Tomonobu Itagaki memorial card before Story Mode credits.

---

## Training and fight HUD

All HUD overlays are host-rendered or read-only with respect to fight timing
and never alter match outcomes.

- **Fight HUD (`Original` / `Damage` / `Stun Meter` / `Both`).** Outside
  Sparring (and online), displays combo damage under the hit counter and/or
  darkens remaining critical-stun threshold on the life bar, matching
  Sparring's bar.
- **Life Bar colour.** Pick **Default**, 16 named colours, or **Custom**
  (`"lifeBarCustom": "RRGGBB"` in `private/launcher.json`). Red and reddish
  custom bars automatically switch pending-damage drain to gold for contrast.
- **Frame Data & Frame Meter (`Off` / `Sparring` / `Always`).**
  - **Skill Info bar:** A DOA6-inspired translucent bar along the bottom of the
    picture (rendered via Dear ImGui at native resolution; works offline in
    Sparring/Training and, on **Always**, in DOA ONLINE rollback fights). Shows
    startup, active and recovery frames (`S (A) R`), strike priority (`Pri`
    0–9, lower wins simultaneous strike clashes), move damage and scaling %,
    critical stun taken vs. threshold, fighter status (standing, crouching,
    airborne, downed, guarding, stunned), move height/limb/type and tracking,
    frame advantage on hit or guard (blue plus, red minus, with `KND`/`CR` and
    `CH`/`HCH` tags), combo and round max damage, total frames, facing
    (`FORWARD` / `BACK TURNED`), and a compact opponent summary.
  - **View controls:** **F4** cycles Left Side (`1 / 3`), Right Side (`2 / 3`)
    and Both Sides (`3 / 3`); **F5** freezes or releases the snapshot (both
    ignored while Alt is held or if bound to a game button).
  - **80-frame Frame Meter (offline Sparring/Training only):** A top-docked
    scrolling timeline under Sparring's top bar with per-phase cells, 10-frame
    tick marks, a startup/total/advantage summary that follows later moves in
    long stun combos, and a phase legend.
- **Hold Feedback (`Off` / `Sparring` / `Always`).** On a hold attempt (P1 in
  Sparring; your own side in a DOA ONLINE rollback fight), shows whether the
  hold landed with its timing grade (**Early Hold**, **Late - Counter**,
  **Late - Hi Counter**) or, on a miss, which hold the attack needed (**High**,
  **Middle Punch**, **Middle Kick**, or **Low**). Inactive in lockstep online
  fights.

---

## Free camera and photo mode

Fly the camera anywhere in offline fight modes (Story, Time Attack, Survival,
Team Battle, Versus, Sparring, Watch and Replay), freeze the scene, hide the
HUD and save clean PNG screenshots. Disabled on menus, the attract loop,
synctests and DOA ONLINE. See [free camera](free-camera.md) for the complete
control list.

- **Activation:** Enable **Free Camera** in the launcher or **PC Settings**,
  then press **F1**, `` ` `` (backquote), or click the right stick — or pick
  **PHOTO MODE** from any offline fight pause menu (including Sparring).
- **Photo mode:** Taking the camera automatically freezes the scene and hides
  the game's 2D HUD while keeping a compact top telemetry bar (mode, freeze
  state, camera slot, speed gear `0.25x`–`16x`, FOV slider, roll angle) and a
  device-aware bottom controls dock (Xbox, PlayStation or keyboard badges).
  Press **P** to resume/freeze, **H** to toggle HUD visibility, **.** (or RB)
  to step one frame while frozen, and **B** / **Escape** to exit.
- **Near-clip and occlusion:** Automatically tightens the near clip plane for
  close-ups and suppresses stage camera-occlusion fades while flying.
- **Clean screenshots:** **F12** (works even when free camera is off) or
  **D-pad Right** while flying saves a PNG without runtime overlays to
  `Pictures/DOA2U` (or `RECOMP_SCREENSHOT_DIR`).

---

## Audio, Jukebox and hit voices

### Native audio and movies

- Music, SFX and voices play through XAudio2 (Windows) or SDL3 (macOS/Linux),
  with 3D voices routed through the game's HRTF tables and I3DL2 reverb.
- Supports **Stereo** or the game's native **5.1 Surround** mix.
- Intro and Story movies play natively.

### Jukebox

Open **BONUS > JUKEBOX** on the main menu (offline) to browse, preview and swap
in-game music.

- **Included and importable albums:** Includes DOA2U's 50 tracks,
  **DOA2U-MOVIES** (extracted from DOA2U's movie files), and **DOA1U** (from
  DOA2U's disc). Import **DOA3**, **DOA4** and **DOAXBV** soundtracks from your
  own discs via:
  - **Import Disc** inside the in-game Jukebox (imports in the background),
  - **Jukebox > Import Disc** or drag-and-drop ISO on the Windows launcher, or
  - `python tools/import_soundtrack.py <ISO or extracted folder>`.
  *(Build the game first: every album is loudness-levelled to DOA2U using
  `recomp_adx_encode`. On Windows, ffmpeg is fetched automatically into
  `tools/ffmpeg` when decoding DOA4.)*
- **Playback and slot assignment:** Pick **Album** and **Track**, press **A**
  to preview/stop, and choose **Play Mode** (`Repeat One`, `Play All` or
  `Shuffle`, advancing after two loops with a fade-out). Choose any game
  **Music Slot** (stage/fighter themes, remixes, Character Select, endings,
  etc.) and press **A** to assign the track; press **A** on **Slot Plays** to
  restore the original music. Assignments save to `jukebox/assignments.txt`.
- **Now-playing toast:** When a track starts, a brief corner toast shows the
  album and track name in the game's HUD font (ASCII only; non-ASCII shows as
  `?`). Toggle with **PC Settings > Audio > Jukebox Toast** (always off online).
- **Renaming and editing:** Use **JukeboxEditor.exe** (**Jukebox > Track
  Editor** in the Windows launcher, built from `tools/jukebox_editor.cs`) to
  preview, rename and assign tracks, or edit `jukebox/<album>/names.txt` by
  hand (`album = ...` and `file = name`).

### DOA4 hit voices

DOA2U's fighters are silent when struck. With your own copy of *Dead or Alive
4*, you can import hit grunts and KO cries for all 15 fighters:

- **Import:** Drag your DOA4 ISO onto the Windows launcher, choose **Audio >
  Import DOA4 Voices**, or run
  `python tools/import_doa4_voices.py <DOA4 ISO, folder or snd.afs>`. (Dropping
  a DOA4 ISO on the launcher imports its Jukebox music first, then its voices.)
  Clips decode to `private/doa4-voice-all/<fighter>` and populate each
  fighter's `selections` folder from `tools/doa4_voice_selections.json` (which
  holds clip mappings only, never audio).
- **Behavior:** Hits are graded by move base damage before combo scaling into
  light (`_HIT_LV1_`), medium (`_HIT_LV2_`) and heavy (`_HIT_LV3_`) grunts
  (spaced at least 0.7 s apart), plus KO cries (`_KO_`, also played in KO
  replays). Online, each player's own **Hit Voices** setting applies and
  rollback re-run frames stay silent so hits voice once.
- **Customization:** Use **VoiceEditor.exe** (**Audio > Voice Editor** on
  Windows, built from `tools/voice_editor.cs`) to audition and assign up to 16
  WAVs per category and tune trigger frequency (live-reloaded within a second
  while the game runs), or place custom WAVs directly in a fighter's
  `selections` folder (the importer never overwrites non-empty `selections`).

---

## Launcher and PC Settings

### Launcher

`Launcher.exe` (Windows) and `./launcher.sh` (macOS/Linux) share a sidebar-rail
UI with grouped settings, per-row descriptions, **Reset Defaults**, and
automatic GitHub release updates (**Updates** page; first launch after an
update rebuilds from `private/play-disc` automatically). After setup,
`DOA2U.exe` (or `./run_game.sh`) launches straight into the game with your
saved `private/launcher.json` settings.

- **All platforms:** **Game** (Start Game, Disc 2 ISO, Build Game), **Video**
  (Resolution, Display Mode, Aspect Ratio, Frame Rate, MSAA, SMAA, Sharpening,
  Ambient Occlusion, Lighting), **Audio** (Output, Hit Voices), **Gameplay**
  (Intro Movies, Unlocks, CPU Costumes, Dedication Card, Free Camera, Texture
  Dump, Keyboard Player), and **Updates** (Release Check, Check at Startup).
- **Windows extras:** **Video > Advanced** (Renderer and VRR), **Audio**
  (Import DOA4 Voices, Voice Editor), **Gameplay** (Key Bindings editor), and
  the **Jukebox** page (Import Disc, Track Editor).

### In-game PC Settings and Quick Settings

Open **SETTINGS > PC SETTINGS** from the main menu, or **QUICK SETTINGS** from
any offline fight pause menu (including Sparring), to adjust settings inside
the game. Every category and setting includes a bottom help description
(translated into English, French, German, Italian and Spanish; Japanese shows
English). Leaving the page saves changes back to `private/launcher.json` (except
the three game volumes, which sync directly with your in-game Options > Sound
profile).

| Category | Setting | Choices | When changes apply |
| --- | --- | --- | --- |
| **Display** | Display Mode | Windowed, Borderless, Fullscreen | Immediately |
| | Resolution | 480p, 720p, 1080p, 1440p, 4K | Immediately |
| | Screen | 4:3, 16:9, 16:10, 21:9, 32:9 | Next launch |
| | Renderer | Direct3D 11, Vulkan, Direct3D 12 | Next launch |
| | VRR | Off, On | Next launch |
| | Frame Rate | 60, 120, 180, 240 fps | Immediately |
| **Graphics** | MSAA | Off, 2x, 4x, 8x | Immediately |
| | SMAA | Off, On | Immediately |
| | Sharpening | Off, Low, Medium, High | Immediately |
| | Ambient Occlusion | Off, On | Immediately |
| | Lighting | Original, Per-pixel | Immediately |
| **Audio** | Audio Output | Stereo, 5.1 Surround | Next launch |
| | Music / S.E. / Voice Volume | 0–100 (synced with game profile) | Immediately |
| | Hit Voices | Off, Quiet, Normal, Loud | Immediately |
| | Jukebox Toast | Off, On | Immediately offline (after DOA ONLINE if online) |
| | Voice Chat | Muted, On, Off | Immediately |
| **Gameplay** | Unlocks | Everything, Earn | Immediately |
| | CPU Costumes | Default, Random | Immediately offline (after DOA ONLINE if online) |
| | Free Camera | Off, On | Immediately offline (after DOA ONLINE if online) |
| | KO Replay | Original, Dynamic | Immediately (off while in DOA ONLINE) |
| | Intro Movies | Play, Skip | Next launch |
| | Dedication | Show, Hide | Immediately |
| | Remember Picks | Off, On | Immediately offline (after DOA ONLINE if online) |
| **HUD** | Life Bar | Default, 16 colours, Custom | Immediately |
| | Fight HUD | Original, Damage, Stun Meter, Both | Immediately |
| | Netplay Stats | Off, On | Immediately |
| | Frame Data | Off, Sparring, Always | Immediately |
| | Hold Feedback | Off, Sparring, Always | Immediately |
| | Input Delay | Auto, 0 F–8 F | Next match |
| **Controllers** | P1–P4 | Live status (controller name / Keyboard / None) | Read-only |
| | Keyboard | P1, P2, P3, P4 | Immediately |
| | Rebind | Opens Button Config (hidden in Quick Settings) | Immediately |

---

## Mods, custom textures and prompts

### File and archive mods

Place mods in `mods/<mod>/` beside the launcher without modifying your disc:

- **Whole files:** Mirror the disc path, e.g. `mods/<mod>/DOA2/<file>.sfd`.
- **Single archive entries:** Use a folder named after the archive and match by
  entry name (full name including `.xpr` or `.cat`) or index, e.g.
  `mods/<mod>/DOA2/<archive>.afs/<entry>.adx` (or `<number>.adx`). If an entry
  exists in multiple archives, provide it in each.
- **Automatic WAV-to-ADX audio:** Plain PCM WAV files (8–32-bit, mono or
  stereo, any sample rate) placed in an archive slot are encoded once to ADX
  and cached in `mods/.cache`, preserving `smpl` loop points (or looping the
  full track if the replaced track looped).
- **Load order and online safety:** Mods load alphabetically or in the order
  listed in `mods/order.txt` (later mods win). Prefix a folder name with `_` to
  disable it. Every active file is logged in `private/play-logs`. Netplay only
  pairs players whose active mod digests match.

### Custom textures

- Place PNG or DDS replacements in `textures/replacement/` named by texture key
  (e.g. `256x256_90b9f6d015002a1c_DXT1.png`) at any resolution; packs made for
  DOA2U-XBERecomp work here too. `A8` and `V8U8` textures remain untouched.
- Enable **Texture Dump** (`PNG` or `DDS`) on the launcher's **Gameplay** page
  (or `RECOMP_TEXTURE_DUMP=png|dds`) to dump each texture once to
  `textures/dumps/` for editing.

### Dynamic button prompts

- **PlayStation glyphs:** When a PlayStation controller is active, on-screen
  Xbox button prompts swap to Cross, Circle, Square, Triangle and L1/R1/L2/R2
  art (Kenney's CC0 Input Prompts pack in `assets/glyphs/playstation`), and the
  launcher hint bars show matching glyphs. Built-in keys cover the game's 64x32
  prompts; add extra resolutions in `textures/playstation-buttons.txt` as
  `<key> = cross,circle`.
- **Keyboard keycap prompts:** When the keyboard is the active input device,
  prompt icons render as rounded keycaps labelled with your current key
  bindings.

---

## Controls and rebinding

Supports Xbox, PlayStation and other SDL3 controllers (hot-plug aware), plus
keyboard input on any chosen player port (**P1** by default).

### Default keyboard controls

| Xbox control | Default key |
| --- | --- |
| D-pad | Arrow keys |
| A / B | **Z** / **X** |
| X / Y | **A** / **S** |
| White / Black | **Q** / **W** |
| Left / Right Trigger | **E** / **R** |
| Start / Back | **Enter** / **Backspace** |
| Menu Confirm / Cancel | **Z** / **X** |

Outside fights the keyboard's A and B come from the **Confirm** and
**Cancel** keys, so rebinding A or B for a fight leaves menus on Z and X.

### Global and feature hotkeys

| Key | Action |
| --- | --- |
| **F11** or **Alt+Enter** | Toggle windowed / fullscreen (uses **Display Mode** fullscreen type) |
| **F3** | Toggle FPS, average frame time, and 1-second slowest frame readout |
| **F1** or **`` ` ``** | Toggle free camera / photo mode (offline fights, when enabled) |
| **P** | Freeze / resume scene (offline fights, when free camera is enabled) |
| **F12** | Save clean PNG screenshot (works with free camera off too) |
| **F4** / **F5** | Cycle Frame Data side (`1/3`, `2/3`, `3/3`) / freeze or release snapshot |
| **F7** | Mute / unmute voice chat microphone |
| **T** / **F8** | Type Live session text chat / hide or show chat overlay |
| Hold **Back** (2 s) | Offline quit-to-desktop prompt (**A** quits, **B** cancels) |
| **Start + Back + LT + RT** | Xbox soft reset |

### Rebinding controls

- **In-game:** Open **Options > Controller > Rebind** or **PC Settings >
  Controllers > Rebind**. The left list holds **Keyboard**, **All
  Controllers**, and each connected controller by name, with the pad picture
  below. The rows on the right scroll through every binding: the eight face
  and shoulder buttons, then the D-pad, Start and Back, then **Default**. Each
  row shows the move as F, P and K bubbles (or a D-pad arrow), its name, and
  what presses it: the A/B/X/Y icon or a PlayStation symbol on a controller,
  or a keycap with the key or button name. The keyboard's list starts with
  its menu **Confirm** and **Cancel** keys. Pick a row, press **A**, then press
  the new key or button (pressing the other device type cancels). **Default**
  resets the selected device.
- **Launcher (Windows):** **Gameplay > Key Bindings** lets you view and edit
  keyboard bindings before launching.
- **Fight-only controller scope:** Controller rebinds apply during active
  fights; menus, pause screens, photo mode and the quit prompt keep standard
  button navigation. Keyboard bindings apply everywhere, except that menus
  take A and B from the Confirm and Cancel keys.
- **Per-model vs. shared controller layouts:** Each controller model keeps its
  own bindings (shared by identical pads and remembered on reconnect). **All
  Controllers** edits the fallback shared layout used by any model without its
  own; **Default** on a single controller clears its model override so it
  returns to the shared layout.
- **Config files (`private/keyboard.json`, `private/controller.json`):**
  Editable by hand (read at startup; invalid entries are logged and skipped).
  Example `keyboard.json`: `{"a": "Space", "b": "Ctrl", "start": "Tab",
  "confirm": "Z", "cancel": "X"}`. A file without `confirm` or `cancel` gives
  them its `a` and `b` keys.
  Example `controller.json` with a DualSense model override (vendor:product ID
  logged on connect, or `guid:<SDL GUID>`):
  `{"a": "LB", "controllers": {"054c:0ce6": {"a": "B", "b": "A"}}}`.
- **Bindable names:**
  - *Xbox buttons:* `up`, `down`, `left`, `right`, `start`, `back`, `a`, `b`,
    `x`, `y`, `white`, `black`, `ltrig`, `rtrig`; keyboard only: `confirm`,
    `cancel`.
  - *Keys:* `A`–`Z`, `0`–`9`, `F1`–`F9`, `F12`, `Up`, `Down`, `Left`, `Right`,
    `Enter`, `Backspace`, `Space`, `Tab`, `Shift`, `Ctrl`, `Esc`. (`F10`, `F11`
    and `Alt+Enter` are reserved and cannot be bound; `F3` and free-camera
    `F1`/`F12`/`P` keep their host actions if bound, whereas `F4`/`F5` yield to
    game bindings.)
  - *Controller buttons:* `A`, `B`, `X`, `Y` (positional, so Cross is `A`),
    `Back`, `Start`, `LB`, `RB`, `LT`, `RT`, `LS`, `RS`, `Up`, `Down`, `Left`,
    `Right`, `Misc`, `P1`–`P4`, `Touchpad`.

---

## Status and known issues

Current release: **0.7.6**. Story, Watch, Sparring, every stage, every ending
and rollback online matches run in development testing, while several newer
features and edge cases are verified in unit/presenter tests or disassembly and
have not yet been exercised in full live playthroughs. Unhandled GPU draws stop
the runner with a diagnostic line in `private/play-logs`.

### Area status

| Area | State |
| --- | --- |
| Boot, menus, attract demo, character select | Working |
| Stages and endings | Every stage, Story ending, credits and epilogue played |
| Tengu's stage (The Miyama) | Selectable before Random (outside offline Tag, and in Live Tag / Team Battle); played in Sparring and Live single battle |
| Story, Watch, Sparring | Played in development runs (including 4K / 60 fps Watch fights on The Burai Zenin); other characters, Versus, Tag, Survival and Time Attack not fully played through |
| Native 16:9, 16:10, 21:9, 32:9, up to 4K, MSAA (up to 8x), SMAA Ultra | Working; `32:9` tried in attract demo and Story character select on D3D11 and Vulkan |
| Direct3D 11 & Vulkan (Windows) | Working (Vulkan not yet tested on AMD) |
| Direct3D 12 (Windows) | Available in launcher; presenter tests pass on NVIDIA, not yet played through |
| macOS (Metal) & Linux / Steam Deck (Vulkan) | Boot, menus and attract demo render at 60 fps with MSAA and SMAA ([building](building.md)) |
| Vulkan HDR (Windows) | Working on one NVIDIA GPU with HDR on; HDR off, live HDR toggle, multi-monitor moves, AMD/Intel and Linux HDR not yet tested |
| CAS sharpening, Ambient Occlusion, Per-pixel lighting | Presenter tests pass across D3D11/Vulkan (and D3D12 for CAS/AO); CAS and AO spotted in runs, not yet played through or tried on Metal |
| High-FPS interpolation (120 / 180 / 240 fps) | Verified in unit and GPU presenter tests on D3D11 and Vulkan; not yet verified in live playthroughs |
| Audio (3D HRTF, I3DL2 reverb, 5.1) & movies | Working |
| Controllers, keyboard & rebinding | Working; PlayStation prompts and the Rebind rows' PlayStation symbols verified in tests/disassembly (not yet tried on a real PlayStation pad) |
| Free camera & Photo Mode | Working in attract demo on macOS; fight-mode gate, tightened near clip and occlusion suppression verified in tests/disassembly |
| Frame Data, Frame Meter, Hold Feedback, Remember Picks, Netplay Stats card | Verified against disassembly and synthetic/presenter tests; not yet fully verified in live Sparring or Live matches |
| Online play (DOA ONLINE & rollback) | Local multi-runner Quick Match, lobbies, Team Battle rollback (no desync) and 3–4 runner spectating verified; friends, invites, rankings and cross-internet play tested in unit tests only ([Xbox Live](xbox-live.md)) |
| DOA TV, Voice Chat (Opus + XHV) & Session Text Chat | Verified in unit tests; live multi-machine sessions not yet tested |
| Hand-written game logic (decompilation) | In progress: 113 hot game/library functions hand-decompiled and bound across 15 tested groups (`RECOMP_DECOMP`), and ~47% of tracked registry functions decompiled/bound/tested (see [README](../README.md#decompilation-progress) and [decomp guide](decomp-guide.md)) |

### Known issues

- A demanding moment on **The Burai Zenin** can still drop a single frame.
- On the safari stage, water reflections leave a visible gap between the
  elephants' reflections.
- The game's bloom glows around bright surfaces as on the Xbox, which reads
  more strongly on a sharp 4K image.
- While a fight is frozen in Free Camera / Photo Mode, stage animations such as
  falling leaves and swaying branches keep moving.
