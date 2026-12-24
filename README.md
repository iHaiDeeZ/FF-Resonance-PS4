# FF Resonance: Final Fantasy Resonance recomp for PS4

<p>
  <img alt="PS4 homebrew" src="https://img.shields.io/badge/PS4-homebrew-1f5fd6">
  <img alt="Switch recomp" src="https://img.shields.io/badge/Switch-static%20recomp-e4302b">
  <a href="LICENSE"><img alt="MIT" src="https://img.shields.io/badge/license-MIT-41b0ff"></a>
</p>

This project runs the Switch version of **Final Fantasy Resonance** (base game, version 0, `0100606026F12000`)
natively on a jailbroken PS4. The game's ARM64 code is translated to C ahead of time and compiled for the PS4's
Jaguar CPU. Its NVN graphics are replayed on Vulkan through Mesa's RADV driver, ported to the PS4's GPU. There's no
emulator and no JIT.

You bring your own game: **nothing of the game is in this repository**. No game code, assets, shaders or keys. A
package built from your dump contains code and shaders translated from your game, so it is for your console only.

## Status

The latest version is **01.19** (24 December 2026). What is known from the console:

- The game boots, plays its movies, loads saves, and runs its areas and battles with sound.
- On a PS4 Pro with Boost Mode, version 01.18 held 30 fps in 40 of 62 ten-second samples of an 11-minute session.
  Most of the others were at 24-29 fps, with short dips in battles that are heavy on effects. That session ended
  without a crash.
- 01.19 is aimed at those dips and hitches. It has passed the PC tests, but it has **not been measured on a console
  yet**.

A launch-model PS4 has not been tested. Its CPU is slower than the Pro's, so expect lower frame rates.

## How it works

| Part | Where | What it does |
|---|---|---|
| Static translation | `tools/build_main.sh`, `tools/full_build.sh`, `port/live/full/` | Lifts the game's three modules to C and links them into one library, `game_full.so`. A set of system library routines is replaced with native code. |
| Runtime | `port/live/rt/` | Stands in for the Switch's operating system: memory, threads, synchronization, files, audio, input, movies. |
| Graphics | `port/live/rt/gfx/` | Records the game's NVN commands and replays them through Vulkan on two threads. |
| Shaders | `tools/xlate_ff/`, `tools/make_shader_pack.py`, `tools/ffrs_library.py` | Translates the game's shaders to SPIR-V on the PC and packs them. The PS4 has no translator. |
| Driver cache | `tools/driver_pc/` | Compiles the pipelines on the PC with the PS4 driver's own compiler, so the console doesn't have to stop for them. |
| PS4 app | `port/live/ps4/` | The package, the driver patch and the PS4 memory layer, with a stand-in for testing on Linux. |

The runtime also runs on Linux with a software Vulkan driver. Captured frames are replayed there and compared from
version to version. [docs/NX2Jaguar.md](docs/NX2Jaguar.md) holds the engineering notes, and
[docs/reusable-runtime.md](docs/reusable-runtime.md) lists what could serve other Switch games.

## Controls

| DualShock 4 | Switch |
|---|---|
| Cross / Circle | A / B, or B / A on a console where Circle confirms |
| Triangle / Square | X / Y |
| L1 / R1, L2 / R2 | L / R, ZL / ZR |
| Sticks, L3 / R3, D-pad | Sticks, stick clicks, D-pad |
| Options | + |
| Touchpad | - |
| **L3 + R3** | The quick menu |

## Quick menu

**L3 + R3** opens it while you play. It has:

- **Video:** handheld (720p) or docked (1080p) rendering, bilinear, AMD FSR 1 or nearest upscaling, sharpening.
- **Performance:** frame rate cap, V-sync, and what to do with effects whose shaders aren't ready.
- **Frame generation:** an experimental mode after AMD FSR 3, off by default.
- **Overlay:** a frame counter.
- **Diagnostics:** frame captures, CPU profiles, thread and freeze reports.

Settings, saves and logs are in `/data/FFRL00001` on the console.

## Building

You need a jailbroken PS4 with GoldHEN, WSL Ubuntu, [ps4-kit](https://github.com/iHaiDeeZ/ps4-kit) and your own dump
of the game. [docs/BUILDING.md](docs/BUILDING.md) has every step, and says which files you have to make yourself
because they come from the game.

This is a source release for people who are used to building ports. There is no ready-made package and no one-click
tool.

## Credits

See [CREDITS.md](CREDITS.md). The recompiler, parts of the runtime and the driver are other people's open-source work.

This project is not affiliated with or endorsed by Square Enix, Nintendo or Sony. All trademarks belong to their
owners.
