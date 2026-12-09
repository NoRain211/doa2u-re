# Features and status

Everything the port adds or changes, in detail. The [README](../README.md)
has the short version.

## Features

- **The whole game, recompiled.** Boot, menus, character select, Story,
  Watch and the attract demo run on the original game code, lifted to C.
- **macOS and Linux.** Native Metal and Vulkan builds through SDL_GPU, for
  Apple Silicon and Intel Macs, Linux PCs and the Steam Deck, from the same
  lifted program and HLSL shaders as Windows. A gamepad settings screen works
  in Steam Game Mode. See [building on macOS and Linux](building.md).
- **Native renderer.** Direct3D 11, Direct3D 12 or Vulkan through SDL_GPU, at 480p to 4K, the game's own 16:9
  widescreen camera and menus (the 3D view also widened to 16:10, 21:9 or 32:9,
  the HUD and menus kept 16:9), MSAA up to 8x,
  SMAA Ultra, AMD FidelityFX CAS sharpening and an opt-in screen-space ambient
  occlusion pass. Water reflections render at the output resolution; bloom and
  lighting follow the game's own passes.
- **Xbox-like pacing and native high-FPS interpolation.** Frames flip on the
  next refresh as on the Xbox, at 60 fps, including heavy rain-stage fights at
  4K. **VRR: On** is for G-SYNC or FreeSync displays and tears on fixed-refresh
  ones; it is not yet verified on a VRR monitor. Opt-in **Frame Rate** (`120`,
  `180` or `240` fps, off at `60`) renders interpolated sub-frames in the
  presenter (cameras, rigid and skinned transforms, CPU-deformed cloth/hair
  vertices, programmable vertex shaders and sliding 2D menus) while keeping the
  guest simulation untouched at 60 Hz for rollback netplay; verified in unit
  and GPU presenter tests on Direct3D 11 and Vulkan, not yet in live game
  playthroughs.
- **Audio and movies.** Music and voices through XAudio2, with 3D voices
  through the game's HRTF tables and I3DL2 reverb, in stereo or the game's
  own 5.1 surround mix. The intro and story movies play.
- **Controllers.** Xbox, PlayStation and other SDL3 controllers, and the
  keyboard for player 1.
- **Free camera.** Take the game's camera in fights and cutscenes and fly it
  anywhere, freeze the scene, hide the HUD and save screenshots. Taking it up
  is photo mode: the scene freezes and the HUD goes. Offline fights also have
  a **PHOTO MODE** entry in the game's own pause menu while the free camera
  is on. Turn it on in the launcher; see [free camera](free-camera.md).
- **Launcher.** `Launcher.exe` picks resolution, anti-aliasing, sharpening,
  ambient occlusion, per-pixel lighting, widescreen, the renderer, VRR, frame
  rate, an
  optional intro-movie skip, 5.1 surround, the unlock setting, random CPU
  costumes, the free camera and the staff-roll dedication card, and remembers
  them. `DOA2U.exe` plays with the same choices. On release
  ZIPs after 0.1.10, the settings launcher on each platform can check GitHub
  for a newer release and install it from its **UPDATE** page; **Check At
  Start** turns the start-up check off. The first start after an update,
  from that page or a tool that unpacks the new ZIP over the old folder,
  builds the game again from `private/play-disc` before it plays.
- **PC Settings in the game.** The main menu has a **PC SETTINGS** entry
  beside **JUKEBOX** and **QUIT GAME**. It opens a page drawn and translated
  like the game's option pages: **Display**, **Graphics**, **Audio**,
  **Gameplay**, **HUD** and **Controllers** are listed on the left, and the
  selected
  category's settings are on the right (A or right goes into them, B comes
  back). In an offline fight, including Sparring, the pause menu also has a
  **QUICK SETTINGS** entry (and **PHOTO MODE** while the free camera is on)
  that opens the same page over the paused fight, and B returns to the pause
  menu. **Display Mode**, **Unlocks**, **CPU Costumes**, **Free Camera**,
  **Dedication**, **Life Bar**, **Fight HUD**, **Frame Data**,
  **Hold Feedback**, **Hit Voices**, **KO Replay**, **Music Volume**,
  **S.E. Volume**, **Voice Volume**, **Netplay Stats**, **Input Delay**,
  **Jukebox Toast**, **Remember Picks**, **Frame Rate** and **Voice Chat** change at once, and so do **Resolution**, **MSAA**,
  **SMAA**, **Sharpening**, **Ambient Occlusion** and **Lighting**, on any
  renderer; the others say they apply the next time the game starts. The three
  volume rows are the game's own Options > Sound volumes, 0 to 100, so they
  always match the game's page; the game saves them in its profile, so the
  launchers do not have them. Leaving the page saves the others for the
  launcher too. **Controllers** shows which controller is on each player
  (**P1** is the keyboard until a controller takes it, and the others read
  **None** until one is plugged in), lets you choose the **Keyboard** player
  port, and has a **Rebind** row that opens the Button Config rebind screen
  (outside Quick Settings). It follows pads being plugged in and removed.
- **Last picks.** PC SETTINGS' **Remember Picks** row (under **Gameplay**, off
  by default) makes Character Select start each controller on the character and
  costume it last confirmed, in every offline mode that opens it, and Stage
  Select start on the last stage it confirmed when the list has it (otherwise
  Stage Select defaults to **Random** in all modes, offline and online; so far
  verified only by synthetic unit tests, not yet in a live game build). The picks
  are kept in `private\last-picks.json`; they are applied offline only, so Live selection
  keeps the game's defaults, and a costume the profile has not earned is not
  preselected.
- **Hold feedback in Sparring and online.** When you try a hold (P1 in
  Sparring; your own side, P1 or P2, in a DOA ONLINE Live rollback fight), a
  brief line says whether it caught the attack and, on a miss, which hold the
  attack needed: **High**, **Middle Punch**, **Middle Kick** or **Low**, read
  from the catch rows of your own character for the attack's height and type
  (the game's six hold motions make these four holds). A catch adds the
  game's timing grade: **Late - Hi Counter**, **Late - Counter** or **Early
  Hold**. PC SETTINGS' **Hold Feedback** row sets it to **Off** (default),
  **Sparring** (offline Sparring and Training only) or **Always** (Sparring
  plus DOA ONLINE rollback fights). An online fight the game keeps on its own
  lockstep shows none.
- **Combo damage and critical stun.** Outside Sparring, the combo's damage
  shows under the game's own hit counter, and while a fighter is in a
  critical stun their life bar darkens the damage left before the stun
  breaks, as Sparring's bar does. **Fight HUD** picks **Both**, **Damage**,
  **Stun Meter** or **Original** (the base game's HUD), online too; neither
  addition changes the fight's state or timing.
- **Frame data.** PC SETTINGS' **Frame Data** row (**Off** by default,
  **Sparring** for offline Sparring and Training only, or **Always** to also
  show in DOA ONLINE rollback fights) shows a DOA6-inspired translucent Skill
  Info bar along the bottom of the active game picture (rendered through Dear
  ImGui at native resolution on Direct3D 11 and SDL_GPU, writing no guest
  memory). Each side shows its last move's startup, active and
  recovery frames (`S (A) R`), strike priority (`Pri`, 0-9, lower wins
  simultaneous strike clashes, read from static analysis of the hit record),
  move damage and scaling percentage, critical
  stun damage taken against threshold, live fighter status (standing,
  crouching, airborne, downed, guarding or stunned), move type (height/limb,
  strike/throw/hold and tracking), frame advantage on hit or on guard (blue for
  plus, red for minus, plus `KND`/`CR` and `CH`/`HCH` counter tags), combo and
  round max damage, total frames, facing (`FORWARD` / `BACK TURNED`) and a
  compact opponent move summary. **F4** cycles between Left Side (`1 / 3`),
  Right Side (`2 / 3`) and Both Sides (`3 / 3`), and **F5** fixes or releases
  the displayed snapshot (both are ignored while Alt is held or if bound to a
  game button). Offline in Sparring and Training, a top-docked 80-frame
  native-resolution frame meter sits under Sparring's top info bar with
  per-phase cells, 10-frame tick marks, a startup/total/advantage summary and a
  phase legend; the Skill Info bar leaves room for Sparring's bottom input
  display, Hold Feedback shifts upward to stay clear of it, and the frame meter
  stays off online. The panel hides on menus, pauses, photo mode and
  free-camera hide, and resets on match or Sparring reset. The DOA6 layout,
  strike priority, extended fields, view controls and frame meter have so far
  been verified against disassembly and synthetic/presenter tests, not yet in a
  live Sparring or Live fight.
- **Life bar colour.** PC SETTINGS' **Life Bar** row picks the life bars'
  colour from 16, at once, or **Custom**: any colour, set as
  `"lifeBarCustom": "RRGGBB"` in `private\launcher.json`. Red and reddish custom
  life bars switch the pending-damage drain bar to gold so damage taken stays
  visible.
- **Netplay stats and input delay.** PC SETTINGS' **Netplay Stats** row (off by
  default) shows a native-resolution translucent telemetry card in the
  bottom-right corner over a rollback fight (lifting above the Frame Data bar
  when both are on): a status indicator, route pill (`P2P`, `RELAY`, or `TEST`),
  `STALL` alert badge, 4-bar connection quality meter, color-coded ping and
  jitter, active input delay and rollback window (or lockstep), last and 1-second
  peak rollback depth, and a 6-second rolling telemetry sparkline
  ([details](rollback-netcode.md#netplay-stats)). PC SETTINGS'
  **Input Delay** row (`Auto` or `0 F` to `8 F`, saved as `"netplayDelay"` in
  `private\launcher.json`) overrides the adaptive delay for each match unless
  `RECOMP_ROLLBACK_DELAY` is set. Both read or steer host session state only,
  changing no guest state, input or traffic; online, **Netplay Stats** applies
  at once and **Input Delay** takes effect on the next match without restarting.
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
  drawn like the game's own, that closes the game at once.
- **Jukebox.** A **JUKEBOX** entry before Quit Game, with its own picture,
  opens a page of the game's own Options menu with the game's music:
  DOA2U's own 50 tracks from the disc, and the soundtracks of Dead or Alive 3,
  Dead or Alive 4 and Dead or Alive Xtreme Beach Volleyball from your own
  discs. **Album** and **Track** choose a
  track (left and right) and A plays or stops it; **Play Mode** is Repeat
  One, Play All or Shuffle (which move on after two loops, fading out).
  **Music Slot** chooses any of the game's music (a fighter's theme, its
  remix, Character Select, the endings and so on) and A gives it the chosen
  track, from the next time that music starts; **Slot Plays** shows what it
  plays, and A there puts its own track back. Assignments are kept in
  `jukebox\assignments.txt`. The game's own sound is muted while a
  track plays; leaving the page returns to the main menu. Each track that
  starts, played on the page or assigned to the game's music, shows its album
  and name in the screen's bottom right corner for a few seconds, in the
  game's own HUD lettering (once per change of track, and above any hint
  line); the game's font has printable ASCII only, so characters in other
  scripts (Japanese names, say) show as `?`, and a long name is cut with
  `...`. **Jukebox Toast** on PC SETTINGS' **Audio** page turns that off, and
  it is off online, where the game plays its own music. To add an album, choose **Import Disc** on the page
  and pick the disc image in the file picker (it imports in the background,
  and the album appears when it is done; on Linux and the Steam Deck the
  picker needs an XDG desktop portal or zenity, and in exclusive fullscreen
  it may open behind the game), choose **Import Disc** on the launcher's
  **JUKEBOX** page, or drop the ISO on the launcher (a DOA3, DOA4 or DOAX
  disc is imported; any other disc is used as the game's disc and built), or
  run `python tools/import_soundtrack.py <ISO or extracted folder>`. A track
  imported while the game runs can be assigned once the game restarts if it
  is longer than every track the game started with. DOA3's and DOAX's tracks
  are ADX already and are copied; DOA4's are decoded with ffmpeg (on Windows
  the import fetches one into `tools\ffmpeg`) and encoded as ADX with their
  loops by `recomp_adx_encode` from the game's build. Every album is then
  levelled to DOA2U's loudness with that encoder, so build the game first. Albums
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
  `mods\<mod>\DOA2\<archive>.afs\<entry>.adx` (or `<number>.adx`). Use the
  entry's full name: `<name>.xpr` and `<name>.cat` are separate entries.
  The same entry can sit in more than one archive; give the file in each.
  An entry can be a plain WAV (8 to 32-bit PCM, mono or stereo, any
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
  are left as the game draws them. A PlayStation pad shows Cross,
  Circle, Square, Triangle and L1/R1 art in place of the game's Xbox button
  prompts, and the launchers' hint bars draw the Cross, Circle and L1/R1
  glyphs. The game's prompts change only for a pad connected before those
  textures load, and no PlayStation pad has been tried yet. The art is
  Kenney's CC0 Input Prompts pack, in
  `assets\glyphs\playstation`. The game's 64x32 prompts are built in; a
  `textures\playstation-buttons.txt` file adds keys for other resolutions,
  one per line as `<key> = cross,circle` (the key is in a dump's file name).
- **Sharper menus.** Both renderers redraw the game's 32-bit 2D art (menus,
  fonts, the HUD) at four times its size with xBRZ the first time each piece is
  shown, so it stays smooth at high resolutions. The redraw runs beside the
  game, so a piece shows at its own size for a few frames first. The Vulkan
  renderer also redraws 8-bit alpha art, which Direct3D 11 samples differently
  and leaves as-is. `RECOMP_UI_UPSCALE=0` turns it off.
- **Saves.** Your profile and unlocks save to `private\play-disc`; every
  character and costume is offered unless you choose **Earn** on the
  launcher's **GAMEPLAY** page. Your profile only ever saves what you have
  earned, so choosing **Earn** later gives it back as it was. The game's soft reset
  (Start + Back + both triggers) restarts it.
- **Built from your disc.** `Launcher.exe` lifts the game from your ISO and
  refuses any executable other than the one the developers tested.

## Controls

**Controls:** the first connected controller, or the keyboard for player 1:
arrows are the D-pad, Enter is Start, Backspace is Back, Z/X are A/B, A/S are
X/Y, Q/W are White/Black and E/R are the triggers. F3 turns on, or off again,
a readout of the frame rate, the average frame time and the slowest frame of
the last second; it starts off. F11 or Alt+Enter switches between a window and
fullscreen, borderless or exclusive as **Display Mode** in the game's **PC
SETTINGS** page chooses.

To rebind, open **Options**, **Controller**, **Rebind** (or **PC SETTINGS**,
**Controllers**, **Rebind**). This opens the game's
Button Config screen with **Keyboard**, **All Controllers** and each connected
controller, by name, in its left list. (With four controllers the six entries
scroll as the cursor passes the last row.) Choose one, pick a button's plate,
press A, then press the new key or controller button on that device; a press
on the keyboard (for a controller) or on a controller (for the keyboard)
cancels. Each plate on the first set reads the action its Xbox button has and
the key or button behind it, such as `F+P = Z` or `KICK = X`: a controller
uses its own port's controller type, the keyboard uses its configured port,
and **All Controllers** uses the menu's active player slot (verified against
disassembly and synthetic tests, not yet in a live session). The key or button
swaps with the Xbox button that had it. Left/Right turns the plates to Up,
Down, Left, Right, Start and Back (showing only the key or button). **Default** restores
that device's defaults, B goes back, and leaving the screen saves. Controller
rebinds apply during fights, while menus, pause screens, photo mode and the
quit prompt keep the standard pad buttons; keyboard bindings apply everywhere.
A controller's buttons belong to its model, so two pads of one model share them,
they come back when it is plugged in again, and they change at once.
**All Controllers** edits the shared buttons, which every model you have not
rebound uses; there, a press on any controller sets the button, and **Default**
puts the shared buttons back to the built-in ones. **Default** on a single
controller drops its own buttons, so it uses the shared ones again.

Rebind saves to `private/keyboard.json` and `private/controller.json`, which
you can also write by hand with the buttons to change, for example
`{"a": "Space", "b": "Ctrl", "start": "Tab"}` or `{"a": "LB", "white": "A"}`.
The buttons in `controller.json` are the shared ones, for controllers of a
model with none of its own. A model's own are under `"controllers"`, keyed
by its vendor and product ids in lower-case hex (or `guid:` and SDL's GUID for
a pad that reports neither), which the session log shows when the pad is
plugged in (`gamepad 'Xbox One Controller' (045e:02ff)`):
`{"a": "LB", "controllers": {"054c:0ce6": {"a": "B", "b": "A"}}}`. A button a
model's entry leaves out starts as the shared one; once a model has its own
buttons, changes to All Controllers do not reach it until **Default** drops
them. Older files, with the shared buttons alone, work as they are.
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
| Tengu's stage, The Miyama | In Stage Select, before Random, outside offline Tag, and in Live Tag and Team Battle; played in Sparring and a Live single battle, where the other side showed the same stepped season |
| Every character and costume | Unlocked by default (the launcher's **Earn** option leaves them to play); profiles save only what was earned |
| Native 16:9 widescreen, 16:10, 21:9 and 32:9, up to 4K, MSAA up to 8x, SMAA Ultra | Working, chosen in the launcher; 32:9 tried only in the attract demo and Story character select, on Direct3D 11 and Vulkan |
| Vulkan renderer on Windows | Working, chosen in the launcher; not yet tested on AMD |
| PlayStation button prompts | New; shown with a PlayStation pad, but not yet tried on a real one |
| Vulkan on a Windows HDR display | Presents through an scRGB swapchain at the window's SDR white level, which composes like Direct3D 11 and 12; working on one NVIDIA GPU with HDR on, checked with Windows Graphics Capture; HDR off, switching HDR while playing, moving between displays, AMD and Intel, and Linux HDR not yet tested. `RECOMP_D3D_HDR=0` turns it off |
| Direct3D 12 renderer on Windows | New, chosen in the launcher; SDL_GPU's presenter tests pass on one NVIDIA GPU; not yet played through |
| CAS sharpening | New, chosen in the launcher or PC SETTINGS; seen on the title screen on Direct3D 11 and Vulkan, and the presenter tests pass on Direct3D 12 too; not yet played through or tried on Metal |
| Ambient occlusion | New and off by default, chosen in the launcher or PC SETTINGS; darkens creases and contact areas of the 3D scene only, never the HUD, menus or effects drawn after it. Seen in the attract demo on Direct3D 11, and the presenter tests pass on Vulkan and Direct3D 12 too; not yet played through or tried on Metal |
| Per-pixel lighting | New and off by default (**Lighting: Per-pixel** in the launcher's **VIDEO** page or PC SETTINGS); changes the authentic look; presenter tests pass on Direct3D 11 and Vulkan; not yet played through or tried on Metal |
| Audio, including 3D voices and reverb | Working |
| Intro and story movies | Play; the launcher can skip the intro ones |
| Xbox and other SDL3 controllers, keyboard | Working; keyboard drives player 1 |
| Free camera, scene freeze, screenshots | Working in the attract demo on macOS; a frozen stage's leaves and branches still move |
| Xbox Live menus | On by default: the game's own Live pages run on the matchmaker, with rollback fights; logging on switches the run to online mode and back. `RECOMP_LIVE=0` turns it off, and the pages then report no account, where **Yes** quits to the desktop in place of the Dashboard. Test build ([Xbox Live](xbox-live.md)) |
| Hand-written game logic | Not started; the game runs as generated code |
| macOS and Linux | Boot, menus and the attract demo render at 60 fps through Metal and Vulkan, with MSAA up to 8x and SMAA ([building](building.md)) |

**Known issues:** a demanding moment on The Burai Zenin can still drop a
single frame, and the safari stage's water leaves a gap between the
elephants' reflections. The game's bloom glows
around bright surfaces as on the Xbox, which reads more strongly on a sharp
4K image.
