<div align="center">

<img src="https://github.com/NoRain211/doa2u-re/releases/download/readme-media/doa2u-logo.png" alt="Dead or Alive 2 Ultimate logo" width="420">

# DOA2U Native PC Port

**Dead or Alive 2 Ultimate, running natively on Windows, macOS and Linux. No emulator. Online play with rollback netcode.**

[![Latest release](https://img.shields.io/github/v/release/NoRain211/doa2u-re?label=alpha)](https://github.com/NoRain211/doa2u-re/releases/latest)
[![CI](https://github.com/NoRain211/doa2u-re/actions/workflows/public-ci.yml/badge.svg)](https://github.com/NoRain211/doa2u-re/actions/workflows/public-ci.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)
![Platform: Windows | macOS | Linux](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-0078D6)

[Download](https://github.com/NoRain211/doa2u-re/releases/latest) ·
[All features](docs/features.md) ·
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

## What is this?

A PC port of the Xbox classic, made by translating the original game code
into a program your computer runs directly. It plays like the Xbox version,
at 60 fps, but at up to 4K, in widescreen, and with a few extras.

## Highlights

- **Up to 4K and widescreen**, including 21:9 and 32:9 ultrawide, with
  anti-aliasing and sharpening.
- **Online play** through the game's own Xbox Live menus, with rollback
  netcode. See [Xbox Live](docs/xbox-live.md).
- **Any controller**: Xbox, PlayStation and others, or the keyboard. Rebind
  buttons from the game's Options menu.
- **Everything unlocked** from the start, or earn it yourself if you prefer.
- **Jukebox** with the game's music, plus the DOA3 and DOA4 soundtracks from
  your own discs, and the option to swap any track in the game.
- **Hit voices** from your own copy of DOA4, since DOA2U's fighters are silent
  when hit.
- **Extras**: a dynamic KO replay, combo damage and stun readouts, life bar
  colours, a free camera for screenshots.
- **Mods and texture packs**: drop files in a folder, no rebuild needed.
- **Steam Deck** support.

The full list, with every option explained, is in
[Features and status](docs/features.md).

## How to play

You need **Windows 10/11 (64-bit)**, about **6 GB** free, an internet
connection for the first setup, and your **Disc 2 ISO**. On macOS, Linux or
Steam Deck, follow [building on macOS and Linux](docs/building.md) instead.

1. Download the ZIP from the
   [latest release](https://github.com/NoRain211/doa2u-re/releases/latest) and
   extract it to a short path, such as `C:\DOA2U`.
2. Open `Launcher.exe` and drag your ISO onto it. Setup takes about 10
   minutes and needs nothing else installed.
3. Pick your settings and press **Start Game**.

After that, `DOA2U.exe` starts the game straight away with your settings.
Press **F11** for fullscreen. Offline, hold **Back** for two seconds to quit.

**Keyboard (player 1):** arrows move, Z/X are A/B, A/S are X/Y, Q/W are
White/Black, E/R are the triggers, Enter is Start, Backspace is Back.

## Status

> [!WARNING]
> **This is an alpha.** Story, Watch and the attract demo play on every
> stage, but many modes and characters have not been played through yet. If
> the game hits something it cannot draw yet, it stops with a message in the
> log. See [the detailed status](docs/features.md#status).

## Reporting bugs

[Open an issue](https://github.com/NoRain211/doa2u-re/issues) saying what you
did and what happened. Attach the last lines of the newest log in
`private\play-logs` (or `private\build-logs` if setup failed). Please don't
upload game files, saves or whole logs.

## Decompilation progress

The game runs as translated code today. The long-term goal is to rewrite it,
function by function, into readable source.

<!-- function-status-grid:start -->
| Area | Named | Decompiled | Bound / tested | Total | Progress |
| --- | ---: | ---: | ---: | ---: | ---: |
| Game | 728 | 617 | 110 | 1,455 | 50% |
| CRI middleware | 68 | 82 | 15 | 165 | 59% |
| SDK / CRT | 143 | 131 | 6 | 280 | 49% |
| Sdk Xvoice | 40 | 0 | 0 | 40 | 0% |
| Untagged | 711 | 508 | 6 | 1,225 | 42% |
| **Total** | **1690** | **1338** | **137** | **3,165** | **47%** |
<!-- function-status-grid:end -->

Progress counts decompiled, bound and tested functions.

## For developers

Building from source, tests, packaging and the decompilation registry are in
[Development](docs/development.md). Read [bring-up](docs/bring-up.md) before
changing the runtime.

## AI assistance

This project uses large language models and AI coding agents extensively for
code, reverse-engineering analysis, debugging, tests and documentation. Their
output can contain mistakes; changes are reviewed and tested, and unverified
behavior is tracked as such.

## License

Original code and documentation are licensed under
[GPL-3.0-or-later](LICENSE); see also [NOTICE](NOTICE). Third-party components
keep their own licenses. The license grants no rights to the game or its assets.
