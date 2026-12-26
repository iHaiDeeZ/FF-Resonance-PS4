<p align="center">
  <img src="docs/images/banner.png" alt="FF Resonance, Final Fantasy Resonance recomp for PS4" width="100%">
</p>

<p align="center">
  <a href="https://github.com/iHaiDeeZ/FF-Resonance-PS4/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/iHaiDeeZ/FF-Resonance-PS4?label=release&color=8fe3ff"></a>
  <img alt="PS4 homebrew" src="https://img.shields.io/badge/PS4-homebrew-1f5fd6">
  <img alt="Switch recomp" src="https://img.shields.io/badge/Switch-static%20recomp-e4302b">
  <img alt="Vulkan on Mesa RADV" src="https://img.shields.io/badge/Vulkan-Mesa%20RADV-d64545">
  <a href="LICENSE"><img alt="MIT" src="https://img.shields.io/badge/license-MIT-ffd28a"></a>
</p>

<h3 align="center">Final Fantasy Resonance, recompiled to run natively on the PS4.</h3>

<p align="center">
  <a href="https://github.com/iHaiDeeZ/FF-Resonance-PS4/releases/latest"><b>⬇ Get the latest release</b></a> ·
  <a href="#getting-started">Getting started</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#the-quick-menu">Quick menu</a> ·
  <a href="#faq">FAQ</a> ·
  <a href="CREDITS.md">Credits</a>
</p>

---

## Overview

FF Resonance brings the Switch version of **Final Fantasy Resonance** to jailbroken PS4 consoles. There's no emulator:
the game's ARM64 code is translated to C ahead of time on your PC and compiled for the PS4's CPU. Its NVN graphics are
replayed on Vulkan through Mesa's RADV driver, adapted to the PS4's AMD GPU.

It installs as an app on the home screen and plays with a DualShock 4. **L3 + R3** opens a quick menu for the
resolution, upscaling, the frame counter and diagnostics.

**You bring your own game.** Nothing copyrighted is in this repository or its releases: no game code, art, shaders or
keys. The package you build holds code and shaders made from your dump, so it's for your console only.

## Highlights

**The whole game, natively**
- All three of the game's modules recompiled ahead of time for the PS4's Jaguar cores: no interpreter, no JIT.
- The hottest library functions run as hand-written x86-64 versions instead of their recompiled code.
- Movies (VP9) decoded on the PS4's CPU, and the game's sound through the PS4's audio output.
- The game's menus and hints show PS4 buttons, or the Switch's if you prefer.
- The game's own saves, kept in `/data/FFRL00001/save` across updates.

**Made for the PS4's hardware**
- Shaders are translated on your PC and packed, because the PS4 has no translator. The tools read the shaders of every
  map and effect from your own dump, so areas you haven't visited yet are covered too.
- Render pipelines can be compiled on the PC with the PS4 driver's own compiler, so the console doesn't have to stop
  for them.
- Graphics commands are replayed on a thread of their own while the game prepares the next frame, and the GPU starts
  on finished parts of a frame early.
- Memory given back piece by piece when it runs low, so long sessions keep going.

**Sharp and smooth**
- Rendered at **720p** (or 1080p) and scaled to the TV's 1080p: bilinear, or **AMD FSR 1** with adjustable sharpness.
- Experimental frame generation after **AMD FSR 3**, off by default.
- A frame counter: frames a second, or frame times with a graph.

**When something goes wrong**
- A log for every session, plus crash and freeze reports.
- **Touchpad + R3** saves a whole frame, with everything needed to replay it on a PC.
- Diagnostics you can switch off in the menu.

## Status

| | |
|---|---|
| Boots, movies, saves, areas, battles, sound | yes |
| Frame rate (v01.18, PS4 Pro with Boost Mode) | 30 fps in 40 of 62 ten-second samples of an 11-minute session; most of the others 24-29, with short dips in battles heavy on effects |
| Frame rate (v01.20, the same console) | 30 fps in 32 of 54 ten-second samples of about 9 minutes of play, most of the others 24-29. Waiting for new pipelines took 0.8 s in all, 0.17 s at most (v01.18: 5.2 s, 3.2 s at most) |
| Frame rate (v01.21, the same console) | 30 fps in 256 of 337 seconds of a short session, three minutes of it on one view. No shader was missing; waiting for new pipelines took 1.2 s in all, 0.2 s at most |
| v01.23 | passes the PC tests, **not played on a console yet** |
| Tested on | one PS4 Pro with GoldHEN; the launch-model PS4 has not been tested |

## Getting started

**You need:** a jailbroken PS4 with **GoldHEN**, an FTP connection to it and about 9 GB free; a PC with **WSL 2**
(Ubuntu); the **OpenOrbis** toolchain (PacBrew); **[ps4-kit](https://github.com/iHaiDeeZ/ps4-kit)**; and your **own**
dump of the Switch base game, `0100606026F12000`, version 0. The 1.0.1 update isn't used.

> **Note:** the releases are source only. There's no package to download and no one-click tool: this is for people who
> are used to building ports.

1. **Extract** your dump's ExeFS and RomFS into `input/extracted/0100606026F12000/`.
2. **Set up** ps4-kit, its graphics driver with this port's patch, and the recompiler.
3. **Recompile** the game's code and build the game library: `tools/full_build.sh ps4`.
4. **Collect the shaders** from your dump and from a run of the Linux build, and pack them.
5. **Build the package:** `bash port/live/ps4/build.sh gfx`.
6. **Copy the data** to `/data/FFRL` and the package to `/data/pkg`, then install it with GoldHEN's
   **Package Installer**.

Every step with its commands is in **[docs/BUILDING.md](docs/BUILDING.md)**, which also says which files only your own
play sessions can make.

> **Tip:** a first build can miss some effects and stutter when something is drawn for the first time. The console
> records what was missing; the last step of the guide feeds that back into your next build.

**Updating:** build the newer version and install it on top of the old one. Your game data, saves and settings stay.

## Controls

| DualShock 4 | Switch |
|---|---|
| Cross / Circle | A / B, or B / A on a console where Circle confirms |
| Triangle / Square | X / Y |
| L1 / R1 | L / R |
| L2 / R2 | ZL / ZR |
| OPTIONS | + |
| Touchpad click (left half) | - |
| Left / right stick | Left / right stick |
| L3 / R3 | Stick buttons |
| D-pad | D-pad |
| **L3 + R3** | Open or close the quick menu |
| **Touchpad + R3** | Capture a frame for a report: hold R3 and click the left half of the pad |

## The quick menu

**L3 + R3** while playing (again, **OPTIONS** or the back button, to close it). **L1 / R1** switch tabs, the D-pad or
the left stick moves and changes values. The game keeps running, though your pad doesn't reach it while the menu is
open. Settings are saved when the menu closes. Rows marked * apply at the next start. The defaults are in bold.

| Tab | Row | Choices |
|---|---|---|
| Video | Render mode * | **Handheld (720p)**, Docked (1080p) |
| | Upscaler | **Bilinear**, AMD FSR 1, Nearest |
| | FSR 1 sharpening | Off, 2.0 (soft) to 0.0 (sharpest), **0.2** |
| Performance | Frame rate cap | 30, **60**, Unlocked |
| | V-sync * | **On**, Off |
| | Replay thread * | **On**, Off |
| | Early GPU start * | Off, every 1, **1.5** or 3 ms |
| | New shaders * | **Effects late**, Wait, Objects late |
| | Occlusion queries * | **On**, Off |
| | GPU write flush * | **Lazy**, Eager |
| | Placed GPU memory * | **Off**, Map (testing) |
| | Native HLE code, direct library calls, branch lookup at each site | **On**, Off |
| Frame gen | Frame generation | **Off**, AMD FSR 3 |
| | Motion source, flow detail, interface handling, debug view | how the extra frames are made |
| Overlay | Frame counter | **Off**, FPS, Detailed |
| | Position | **Top left**, or any other corner |
| | Button icons * | **PlayStation**, Nintendo Switch: the buttons the game shows in its menus |
| | Motion controls | **On**, Off: whether the game gets the controller's motion |
| Diagnostics | Capture a frame, record a CPU profile, thread report | saved in `/data/FFRL00001` |
| | Freeze report, long-wait log, GPU timings, performance log and more | each with its own switch |
| About | Build, game, CPU, GPU, shaders | and **Restore defaults** |

## Your files

The game's data, copied once by you, sits in **`/data/FFRL/`**:

- `romfs/`: the game's files from your dump
- `game_full.so.ffz`, `images/`: the recompiled code and the game's modules

Everything the app writes sits in **`/data/FFRL00001/`**:

- `save/`: your saves. Back these up.
- `settings.ini`: the quick menu's settings
- `live.log`, `live.prev.log`, `boot-trace.log`: the logs of the last sessions
- `crash.log`, `hang.log`: crash and freeze reports
- `diag/`, `profiles/`: frame captures and CPU profiles
- `shader-miss/`, `pipeline-*.history`: what your next build can use to miss fewer effects
- `mesa-cache/`: the graphics driver's shader cache

## FAQ

**Why isn't there a package to download?**
It would hold code and shaders translated from the game. You build it from your own copy; the releases are source only.

**Which version of the game works?**
Only the base game, version 0. The recompiled code, the native routines and the shader lists are made for its exact
modules. The build IDs are in [docs/BUILDING.md](docs/BUILDING.md).

**Why does it stutter the first time something appears?**
A new shader or pipeline isn't ready yet. The more of them your build has prepared, the rarer that gets.

**An effect is missing or appears late.**
With *New shaders: Effects late*, a new particle or glow shows up a few frames later instead of holding the frame. An
effect that never appears lacks its shader: it's recorded in `shader-miss/` for your next build.

**An area is empty: only the hero and fog are there.**
Its shaders aren't in your pack. Before v01.21 the tools covered the effects but not the maps; run step 10 of
[docs/BUILDING.md](docs/BUILDING.md) again with the new version.

**How do I change the language?**
On the title screen, open **Options** and pick *Text Language*. The game restarts itself to change it. This has only been
tested on the PC so far: if the game just closes on your PS4, start it again and it comes up in the new language.

**Are there motion controls?**
Since v01.23 the DualShock 4's motion sensors reach the game, but the game doesn't seem to use them: none of its
controller layouts has a motion input, and turning or shaking the controller changed nothing in the overworld.

**Does it need a PS4 Pro?**
Only a Pro has been tested. The CPU is the limit in busy scenes, so expect less from a launch-model PS4. On a Pro,
turn on **Boost Mode** in the PS4's settings.

**How do I report a bug?**
[Open an issue](https://github.com/iHaiDeeZ/FF-Resonance-PS4/issues) with `live.log` and, if there is one, `crash.log`
or `hang.log`, your PS4 model and firmware, and what you were doing. Please don't attach frame captures: they contain
parts of the game.

## How it works on the PS4

| Part | Where | What it does |
|---|---|---|
| Game code | `tools/full_build.sh`, `port/live/full/` | Links the recompiled modules into one library, with native versions of hot routines |
| Runtime | `port/live/rt/` | Stands in for the Switch's system: memory, threads, files, audio, input, movies |
| Graphics | `port/live/rt/gfx/` | Records the game's NVN commands and replays them on Vulkan |
| Shaders | `tools/xlate_ff/`, `tools/make_shader_pack.py`, `tools/ffrs_library.py` | Translates the game's shaders to SPIR-V on the PC and packs them |
| Driver cache | `tools/driver_pc/` | Compiles the pipelines on the PC with the PS4 driver's compiler |
| PS4 app | `port/live/ps4/` | The package, the driver patch and the PS4's memory layer |

The runtime also runs on Linux, where captured frames are replayed and compared between versions. The engineering notes
are in [docs/NX2Jaguar.md](docs/NX2Jaguar.md), and [docs/reusable-runtime.md](docs/reusable-runtime.md) lists what could
serve other Switch games.

## Good to know

- v01.23 hasn't been played on a console yet (see [Status](#status)).
- The game keeps running while the quick menu is open.
- There are no save states; save in the game.
- A frame capture takes 200-600 MB. Turn off *Capture replay data* to save only the pictures and lists.

## Thanks

- **[TotK Recomp](https://github.com/valentderah/totk-pc-recomp)** by Valiantsin Dzerakh: the recompiler, and the base
  of much of the runtime
- **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by Peiikai, **[MacNativeGames](https://github.com/ly05010419/MacNativeGames)**
  and **[d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile)** by jhaizhou: the work TotK Recomp and this runtime
  build on
- **[Ryujinx](https://ryujinx.app)**: the shader translator
- **[Mesa](https://mesa3d.org)**: the RADV Vulkan driver that draws every frame
- **[AMD FidelityFX](https://github.com/GPUOpen-Effects/FidelityFX-FSR)** and
  **[ps5-fgng](https://github.com/Swordpdf/ps5-fgng)**: FSR 1 and the optical flow of the frame generation
- **[PromptFont](https://github.com/Shinmera/promptfont)** by Yukari Hafner: the PS4 buttons in the game's menus
- **[OpenOrbis](https://github.com/OpenOrbis)** and **[PacBrew](https://github.com/PacBrew)**: the PS4 toolchains

Everyone involved, with licences, is listed in **[CREDITS.md](CREDITS.md)**.

## License and disclaimer

This project's own code is released under the **MIT License**. See [LICENSE](LICENSE). Code from other projects keeps
its own licence: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

This is a fan-made project with no ties to Square Enix, Nintendo, Sony Interactive Entertainment or the authors of the
projects it builds on. Final Fantasy is a trademark of Square Enix; Nintendo Switch is a trademark of Nintendo;
PlayStation and PS4 are trademarks of Sony Interactive Entertainment. Please only play games you own. This project won't
help you find or share game files.
