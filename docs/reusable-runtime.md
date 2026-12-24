# Using this runtime for other Switch games

This page records what in the FF Resonance live runtime is generic, what is tied to this game, and the plan to separate the two.

## What is already generic

| Part | Files | Works for |
| --- | --- | --- |
| Kernel: SVCs, threads, sync, memory, IPC services (sm, fs, hid, audio, applet, vi, nvdrv, mm:u) | `port/live/rt/*.c` | any Switch title that uses the official SDK |
| NVN → Vulkan front end and back end | `port/live/rt/gfx/` (`nvn_*`, `vk_backend.c`, `tex*`, `vk_formats.c`) | any NVN game; `nvn_ff.c` holds the procs Unreal Engine's NVN RHI uses |
| Shader translation and the offline pack (PS4 has no translator) | `gfx_shader.c`, `tools/build_xlate.py`, `tools/make_shader_pack.py` | any NVN game; the PS4 reports misses that are translated on the PC |
| Movies through `movie::Decoder` (VP9 only, via libavcodec) | `movie.c` | games that play VP9 video through the SDK's `movie::Decoder` |
| PS4 platform: direct memory, identity guest map, lazy backing, FFZ loading, logs, env | `platform_ps4.c`, `ffz.c`, `port/live/ps4/` | any title |
| Quick menu, settings file, frame counter, FSR 1, diagnostics, frame generation | `quickmenu.c`, `settings.c`, `gfx/overlay.c`, `gfx/fsr1.c`, `diag/`, `gfx/framegen/` | any title (frame generation needs the game's velocity and depth passes to be identified) |
| Lifting ARM64 to C, `game_full.so`, dispatch table, HLE replacements | `tools/` lifter, `tools/full_build.sh`, `port/live/full/`, `hle/` | any NSO set; HLE entries are matched by a hash of the guest function's bytes, so they apply to every game built with the same SDK or engine version |

## What is tied to FF Resonance

1. **IDs and paths**
   - `RT_PROGRAM_ID` in `rt.h`.
   - The default paths in `main.c`: `/data/FFRL`, `/data/FFRL00001`, `input/extracted/0100606026F12000`.
   - `FFRL_DATA` / `FFRL_APP0` in `platform_ps4.c`.
   - The settings path in `settings.c` and the Mesa cache and shader-miss folders in `gfx_platform_ps4.c`.
   - The package title, title ID `FFRL00001` and the upload manifest in `port/live/ps4/build.sh`, `CMakeLists.txt` and `upload_manifest.sh`.
2. **Display strings**: the menu title in `quickmenu.c` and the boot log lines.
3. **Shader handle layout**: the c[2] bases (comb 0x20, img 0x120, tex 0x168, samp 0x568) are job settings in `tools/xlate_ff/Program.cs`. They match TotK's and FF's NVN RHI layout, but another game can differ.
4. **Game knowledge kept as comments or constants**: for example the distance-field streaming crash notes and occlusion-query behaviour (UE5-generic), movie file names (documentation only), and frame-generation pass identification (which passes are velocity, depth and UI).

## Plan

1. **One game profile.** A single `port/live/game_profile.h`, or a `game.ini` read at boot, holding:
   - title ID, name and short code (`FFRL`);
   - data and save folders;
   - shader-translator job values;
   - known entry hooks (`nnMain`, `nvnBootstrapLoader`, found by symbol and generic);
   - optional per-game fixes, keyed by guest function byte hash.

   Every item in the list above reads from it. FF Resonance becomes the first profile.
2. **Scripts take the profile.**
   - `build.sh`, `CMakeLists.txt` and `upload_manifest.sh` take the profile (title ID, package name, data folder) instead of fixed `FFRL` strings.
   - `tools/full_build.sh` and the lifter take the NSO set and output names from it.
3. **Bring-up checklist for a new game**, in this order:
   1. Extract the NSOs and RomFS.
   2. Lift them and run the IPC self-test.
   3. Boot to `nnMain` with `FF_NVN=park`.
   4. Run gfx on Linux with the translator to collect shaders.
   5. Make the pack.
   6. Build the PS4 package.
   7. Iterate with the diagnostics capture and Linux replay.
4. **Later, a separate repository.** Split into a `switch-live-runtime` kit plus one game folder per title. That is worth doing once a second game boots.
