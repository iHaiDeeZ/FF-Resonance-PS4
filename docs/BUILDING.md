# Building FF Resonance for PS4

This repository holds source code only. You bring your own copy of the game, and everything made from it stays on your PC and your console.

Run every command from the project root in WSL Ubuntu unless a step says otherwise. Steps marked **(not verified)** were worked out from the scripts, or used in a different setup, and have not been run in the form shown here.

## Overview

| Step | Makes | Needed for |
|---|---|---|
| 1. Extract the game | `input/extracted/0100606026F12000/` | everything |
| 2. Reference checkout | `references/totk` | everything |
| 3. ps4-kit and the driver | `~/ps4-kit`, `~/ps4kit-build` | the package |
| 4. Lift the game code | `build/lifted/` | everything |
| 5. Module images | `build/resume-bulk/{main,subsdk0,sdk}` | the console and Linux |
| 6. Game library | `build/full/ps4/game_full.so` | the console |
| 7. RomFS index | `build/live-linux/romfs/romfs_index.bin` | the package and Linux |
| 8. Shader translator | `build/xlate/publish/` | shaders |
| 9. Linux build | `build/live-linux/ffrs_live_gfx` | collecting shaders, driver cache |
| 10. Shader pack | `build/ffrs_shaders.pack` | the `gfx` package |
| 11. Package | `build/live-ps4/v<version>/` | the console |
| 12. Copy to the console | `/data/FFRL`, `/data/pkg` | playing |
| 13. Improve it from your own sessions | more shaders, pipeline lists, driver cache | fewer missing effects and hitches |

## Requirements

### Game

- Your own dump of the Switch base game: application `0100606026F12000`, version 0. The code addresses, native routines and shader keys belong to that build. The 1.0.1 update is not used.

Build IDs, without zero padding:

| Module | Build ID |
|---|---|
| main | `84e182f72ee1da4f477804bd05b54c15` |
| subsdk0 | `ab62fe8edd07a6a293f885d54359e5599ccada89` |
| sdk | `0023a1b06130cd795f7bc4613772af0af71c8cfd` |

### PC

- WSL 2 with Ubuntu. The project was built on Ubuntu 26.04.
- clang, lld and llvm 21 (`clang-21`, `clang++-21`, `ld.lld-21`, `llvm-ar-21`, `llvm-ranlib-21`, `llvm-objcopy-21`, `llvm-strip-21`, `llvm-nm-21`).
- A host C compiler named `cc`, plus `cmake`, `ninja`, `meson` (the kit installs its own), `readelf`, `rsync`, `git`, `curl`, `pkg-config`, `glslangValidator`, the zlib development files and Python's `venv` module.
- Python 3 with `numpy`, `lz4`, `unicorn` and `Pillow` (for the button pictures). Versions used: numpy 2.3.5, lz4 4.4.5, unicorn 2.1.4. `port/prepare_init.py --fast` is written for unicorn 2.1.4.
- The OpenOrbis toolchain from PacBrew at `/opt/pacbrew/ps4/openorbis`. Set `OPENORBIS` if it is elsewhere. Movies use the FFmpeg libraries in its `usr/lib`; without them movies play without a picture.
- The .NET 10 SDK for the shader translator. The project builds the translator on Windows and calls the `.exe` from WSL.
- For the Linux build: `libvulkan.so.1` and a Vulkan 1.3 driver. Mesa's lavapipe works, at a few frames per second.

### Console

- A jailbroken PS4 with an FTP server (port 2121 is assumed) and about 9 GB free for the game data, plus the package.

### Reference checkouts

| Repository | Folder | Revision | Used by |
|---|---|---|---|
| https://github.com/valentderah/totk-pc-recomp | `references/totk` | `a08476d1d70f9b88148bf60b630d14201d849fcb` | lifter, runtime headers, shader translator. Required. |
| https://github.com/iHaiDeeZ/ps4-kit | `~/ps4-kit` | `9c4db0d987978a6f8220df19c1b2b7f4ca25ffb1` | toolchain, runtime, graphics driver, packaging. Required. |
| https://github.com/iHaiDeeZ/SSBU | `references/SSBU` | `7e83c0eb9367c657960876f1ea2b4b5491d99099` | only `homebrew/ps4/build.sh` (older startup tests). Optional. |

`references/`, `input/` and `build/` are ignored by git. Keep it that way: they hold game data and files made from it.

## 1. Extract the game

Extract the program content of your dump with a tool of your choice and the keys of your own console **(not verified: no script here does this)**. The result must look like this:

```text
input/extracted/0100606026F12000/exefs/   main, main.npdm, rtld, sdk, subsdk0
input/extracted/0100606026F12000/romfs/   the RomFS tree (14 files), including FFRS/Content/Paks/
```

Check it against the build IDs above:

```sh
python3 tools/inspect_exefs.py input/extracted/0100606026F12000/exefs
```

## 2. Reference checkout

```sh
git clone https://github.com/valentderah/totk-pc-recomp.git references/totk
git -C references/totk checkout a08476d1d70f9b88148bf60b630d14201d849fcb
python3 tests/check_probe.py      # optional: checks the lifter against Unicorn
```

## 3. ps4-kit and the graphics driver

The kit's build tree is `~/ps4kit-build`. Keep the kit at `~/ps4-kit`, because its flags break on paths with spaces.

```sh
git clone https://github.com/iHaiDeeZ/ps4-kit.git ~/ps4-kit
git -C ~/ps4-kit checkout 9c4db0d987978a6f8220df19c1b2b7f4ca25ffb1
bash ~/ps4-kit/toolchain/build-libcxx.sh       # makes the sysroot; downloads LLVM's sources   (not verified)
bash ~/ps4-kit/scripts/seed-build-tree.sh      # the rest of ~/ps4kit-build                    (not verified)
bash ~/ps4-kit/gpu/build-mesa.sh               # clones and builds the driver (RADV)
```

By default `seed-build-tree.sh` copies a sysroot from another port's tree and stops if there is none. Building the sysroot first avoids that.

This port adds its own changes to the driver, in `port/live/ps4/ffrl-driver.patch`. The patch applies to the driver sources of the kit revision above:

```sh
git -C ~/ps4kit-build/src/mesa apply "$PWD/port/live/ps4/ffrl-driver.patch"
bash ~/ps4-kit/gpu/build-mesa.sh               # builds again with the patch                    (not verified)
```

The project itself keeps the patched driver separately, with sources in `~/ffrl-mesa/src` and the build in `~/ffrl-mesa/build`, configured with the options in `build-mesa.sh`. `build.sh gfx` uses that build when it exists, otherwise `~/ps4kit-build/build/mesa`. `PS4_MESA_BUILD` names another one.

## 4. Lift the game code

```sh
for m in main subsdk0 sdk; do
    python3 references/totk/recomp/gen.py --exefs input/extracted/0100606026F12000/exefs \
        --out build/lifted --modules $m --jobs 2 --no-callee-saved-trust
done
```

This is the call `tools/build_main.sh` makes. That script also compiles each module into `build/jaguar`, which the live runtime does not use, so the loop above skips it.

It writes the generated C code, the function tables, `build/lifted/layout.h` and `build/lifted/layout.json`. Each module has a `manifest.json` that lists unsupported instructions. The function counts should be 325,211 (main), 13,936 (subsdk0) and 40,472 (sdk).

## 5. Module images

```sh
python3 port/prepare_init.py build/resume-bulk --main-only
```

This writes the relocated modules `main`, `subsdk0` and `sdk` that the runtime loads. The other files in the folder belong to an older startup test.

## 6. Game library for the PS4

```sh
bash tools/full_build.sh ps4        # build/full/ps4/game_full.so
```

The result is about 440 MiB. A full build took 16 minutes with 14 jobs on a 14-core desktop PC. `FULL_JOBS` sets the number of parallel compiles (default 12; a large file needs about 400 MiB of memory). `port/live/full/README.md` describes the other settings.

Optional check on Linux:

```sh
bash port/live/full/check_full.sh ps4
```

## 7. RomFS index

```sh
mkdir -p build/live-linux/romfs
python3 port/live/rt/make_romfs_index.py input/extracted/0100606026F12000/romfs build/live-linux/romfs/romfs_index.bin
```

## 8. Shader translator

On Windows, with the .NET 10 SDK:

```powershell
python tools/build_xlate.py
```

This makes `build/xlate/publish/totk_xlate.exe`, which WSL can call directly.

The same script runs on Linux and makes `totk_xlate` without `.exe` **(not verified)**. In that case:
- set `FF_XLATE=build/xlate/publish/totk_xlate` for the Linux runtime;
- pass `--xlate build/xlate/publish/totk_xlate` to `make_shader_pack.py misses`, unless it finds the file itself.

## 9. Linux build of the runtime

It runs the game on the PC. You need it to collect shaders and to make the driver cache.

```sh
bash port/live/rt/build_lift.sh 9       # build/live-linux/obj, about 25 minutes, once
bash port/live/rt/build_rt.sh           # build/live-linux/ffrs_live
bash port/live/rt/build_gfx.sh          # build/live-linux/ffrs_live_gfx
```

Movies need a static FFmpeg with the VP9 decoder in `build/live-linux/ffmpeg-vp9`. Without it they play without a picture.

## 10. Shader pack

The console never translates shaders. It reads them from `build/ffrs_shaders.pack`, and the `gfx` package cannot be built without that file. Fill the shader cache `build/shader-cache` in one or both of these ways, then pack it.

**From a run on the PC.** The runtime translates what the game draws, with the answers the PS4's GPU would give:

```sh
FF_XLATE_SUBGROUP=64 FF_NVN=vulkan FF_LOG=build/live-linux/run.log build/live-linux/ffrs_live_gfx --seconds 600
```

`FF_INPUT_SCRIPT` presses buttons; its format is in `port/live/rt/services_host.h`. To also record every program the game sets, drawn or not, add `FF_SHADER_HARVEST=build/live-linux/harvest` and translate the records afterwards:

```sh
python3 tools/make_shader_pack.py misses build/live-linux/harvest
```

**From the dump.** This covers the shaders of the game's maps (ground, buildings, trees, props) and of its Niagara effects, including those you have not seen yet: about 11,000. Without the maps' shaders whole areas stay empty, because the console records a pixel shader only once its vertex shader is there. The cache needs the translator's identity first. A run on the PC writes it; otherwise copy it **(not verified)**:

```sh
mkdir -p build/shader-cache && cp build/xlate/publish/totk_xlate.id build/shader-cache/xlate.id
```

```sh
python3 tools/ffrs_library.py index
python3 tools/ffrs_library.py records build/library/records
python3 tools/make_shader_pack.py misses build/library/records --jobs 5
python3 tools/ffrs_library.py prune build/shader-cache
```

`records` takes `--set world` for the maps only, or `--set battle`, `event` or `field` for some of the effects.

**Pack:**

```sh
python3 tools/make_shader_pack.py pack --compress       # build/ffrs_shaders.pack
```

A shader the pack lacks does not stop the game. Its draws are left out and it is recorded for step 13.

## 11. Package

Make the PS4 button pictures first. They replace the Switch buttons in the game's menus and are drawn into copies of the game's own picture packages, so they come from your dump too:

```sh
python3 tools/ps4_buttons/make_buttons.py       # build/ffrl_buttons.bin
```

Set `FFRL_BUTTONS=0` to build without them. Then the first build, without pipeline lists and driver cache:

```sh
FFRL_VERSION=01.00 FFRL_AHEAD=0 FFRL_DRIVER_CACHE=0 bash port/live/ps4/build.sh gfx
```

| Output | Contents |
|---|---|
| `build/live-ps4/v01.00/FFRL-Live-gfx-v01.00.pkg` | the package, title `FFRL00001`, with a `.sha256` beside it |
| `build/live-ps4/v01.00/ffrl_live-gfx.elf`, `.oelf` | for reading crash addresses |
| `build/live-ps4/data/FFRL/` | the game library and the images, compressed for the console |
| `build/live-ps4/upload/manifest.txt` | every file the console needs, with sizes |
| `build/live-ps4/upload/ftp_upload.sh` | the same as FTP uploads. The build never runs it. |

- `clean` as a second argument starts the build folder over.
- Without `gfx` you get a variant without graphics that stops when the game starts NVN.
- `FFRL_PKG_LIB=1` puts the game library into the package instead of `/data/FFRL`.
- The icon is `port/live/ps4/icon0.png` if you provide one (512x512, 24-bit PNG without alpha), or the file `FFRL_ICON` names, otherwise the OpenOrbis sample icon.

## 12. Copy to the console

Upload the game data once, and again only when a source file changes:

```sh
PS4_FTP=ftp://<console-ip>:2121 bash build/live-ps4/upload/ftp_upload.sh
```

Then upload the package:

```sh
bash ~/ps4-kit/scripts/upload.sh build/live-ps4/v01.00/FFRL-Live-gfx-v01.00.pkg <console-ip>
```

`upload.sh` removes older versions of the same package from `/data/pkg`. The kit's notes warn that uploads sent from inside WSL were undone by the console and recommend Git Bash on Windows. `ftp_upload.sh` contains the WSL path of the project, so it needs WSL or an adjusted `cd` line. Either way, check afterwards that the files are there with the sizes in `manifest.txt`.

Install the package from `/data/pkg` with the console's package installer **(not verified: not part of the scripts)**.

### Files on the console

| Path | Contents | Written by |
|---|---|---|
| `/data/pkg/` | the package | you |
| `/data/FFRL/game_full.so.ffz` | the recompiled game, about 173 MB | you |
| `/data/FFRL/images/main.ffz`, `subsdk0.ffz`, `sdk.ffz` | the module images, about 63 MB | you |
| `/data/FFRL/romfs/` | the extracted RomFS tree, same relative paths, about 9 GB | you |
| `/data/FFRL00001/save/` | your saves. Back these up. | the game |
| `/data/FFRL00001/live.log`, `live.prev.log`, `crash.log`, `boot-trace.log` | logs of the last runs | the runtime |
| `/data/FFRL00001/settings.ini` | the quick menu's settings | the runtime |
| `/data/FFRL00001/shader-miss/` | shaders the pack lacked | the runtime |
| `/data/FFRL00001/pipeline-v1.history`, `pipeline-missed-v1.history` | pipelines your sessions used | the runtime |
| `/data/FFRL00001/mesa-cache/` | the driver's own shader cache | the driver |
| `/data/FFRL00001/env.txt`, `args.txt` | optional settings, see `port/live/ps4/env.txt.example` | you |

## 13. Improve it from your own sessions

Everything in this step is optional. It fills in missing effects and removes hitches.

### Missing shaders

```sh
python3 tools/nx2jaguar_sync.py <console-ip> FFRL00001 build/shader-miss-ps4
python3 tools/make_shader_pack.py misses build/shader-miss-ps4
python3 tools/make_shader_pack.py pack --compress
python3 tools/make_shader_pack.py check build/shader-miss-ps4
```

### Pipeline list

The package carries `build/ffrl_pipelines.nxj` when it exists, and the console prepares those pipelines at startup. Copy the two `pipeline-*.history` files from the console into a folder such as `build/from-console`, then run:

```sh
python3 tools/nx2jaguar_pipelines.py build/ffrl_pipelines.nxj build/from-console/pipeline-v1.history \
    --missed build/from-console/pipeline-missed-v1.history --misses build/shader-miss-ps4 \
    --pack build/ffrs_shaders.pack --no-compute-guesses
```

Next time, add the old `build/ffrl_pipelines.nxj` to the inputs. A PC run records pipelines too, with `FF_PIPELINE_RECORD=<new file>`. Those name the PC driver's depth format: where it is D24 (`VK_FORMAT_D24_UNORM_S8_UINT`, 129), the console uses D32 (`VK_FORMAT_D32_SFLOAT_S8_UINT`, 130) and never finds the pipeline. No tool here converts them.

### Pipelines prepared ahead of time

The game's files tell which pipelines belong to the shaders it is loading. This needs the pipeline list from above, because the render states come from recorded pipelines. Options for the whole tool, such as `--pack`, go before the subcommand.

```sh
python3 tools/ffrs_library.py list build/ffrl_shader_index.tsv
python3 tools/ffrs_library.py --pack build/ffrs_shaders.pack recipes build/predicted.nxj --states 1 --simulations
python3 tools/nx2jaguar_ahead.py build/ffrl_pipelines.nxa build/predicted.nxj \
    --index build/ffrl_shader_index.tsv --pack build/ffrs_shaders.pack \
    --misses build/shader-miss-ps4 --known build/ffrl_pipelines.nxj
```

v01.21's list was made with `--states 1 --simulations`. The file names are examples.

### Compiled driver cache

This compiles the pipelines on the PC with the console's own driver code:

```sh
MORE=build/predicted.nxj bash tools/driver_pc/make_driver_cache.sh ~/ps4kit-build/build/mesa \
    build/live-linux/ffrs_live_gfx build/ffrs_shaders.pack build/ffrl_pipelines.nxj build/driver-cache
```

Use `~/ffrl-mesa/build` instead if your patched driver is there: it must be the driver the package links. Leave out `MORE` if you have no `.nxa` table.

Make the cache again after every change of the driver, the shader pack or the pipeline list. `build.sh` compares them and stops when they do not match.

### Build again

```sh
FFRL_VERSION=01.01 bash port/live/ps4/build.sh gfx
```

Keep `FFRL_AHEAD=0` or `FFRL_DRIVER_CACHE=0` for the parts you did not make. If `build/ffrl_pipelines.nxa` is packaged together with a driver cache, that cache must have been made with `MORE`.

## What you cannot get from this repository

None of these files are published, because they contain the game's code or data or are made from it.

| Not included | Where it comes from |
|---|---|
| Game files, keys, module images | Your own dump: steps 1 and 5 |
| Recompiled game code (`build/lifted`, `game_full.so`) | Your own dump: steps 4 and 6 |
| Translated shaders (`ffrs_shaders.pack`) | Your own dump: a PC run and the game's own shader list, step 10 |
| Shaders that neither of those reached | Only your own play sessions: the console's `shader-miss` folder, step 13 |
| Pipeline list (`ffrl_pipelines.nxj`) | Only your own sessions: `pipeline-v1.history` from the console, step 13 |
| Predicted pipelines (`ffrl_pipelines.nxa`) | Your own dump, but only once you have a recorded pipeline list |
| Compiled driver cache (`driver-cache*.foz`) | Your PC, from your shader pack and pipeline list, step 13 |
| Service self-test (`conformance.bin`) | Your own dump, see below. Not needed to play. |
| Package icon art | Your own picture, or the OpenOrbis sample |

A first build from a dump alone can therefore run with missing effects and with hitches when something is drawn for the first time. Both get better as you repeat step 13.

The self-test file comes from a long emulated startup **(not verified in this form)**:

```sh
python3 port/prepare_init.py build/startup --fast --compact --bulk-recomp
mkdir -p build/live-linux/ipc_ref
python3 port/live/rt/make_ipc_vectors.py build/startup/init_layout.h build/live-linux/ipc_ref/conformance.bin
```

## Common problems

| Message | Cause |
|---|---|
| `missing ~/ps4-kit` | Step 3 |
| `no prebuilt RADV at ...` | `build-mesa.sh` has not finished, or `PS4_MESA_BUILD` names the wrong folder |
| `no shader pack at ...` | Step 10 |
| `no button pictures at ...` | Step 11, or set `FFRL_BUTTONS=0` |
| `no table at ...` | Make the `.nxa` table or set `FFRL_AHEAD=0` |
| `no driver cache at ...` | Make the cache or set `FFRL_DRIVER_CACHE=0` |
| `... was made by other driver code`, `... from other shaders or recipes` | Make the driver cache again |
| `no .../xlate.id` | The shader cache has no translator identity, step 10 |
| `$'\r': command not found` | The scripts were checked out with Windows line endings. Clone inside WSL, or with `core.autocrlf` off. |

