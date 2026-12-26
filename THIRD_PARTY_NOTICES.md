# Third-party notices

Code in this repository that comes from other projects, with its copyright and licence. Paths are relative to the
repository root; `rt/` stands for `port/live/rt/`. [CREDITS.md](CREDITS.md) says what each part is used for.

## MIT

| Origin | Copyright | Files |
| :--- | :--- | :--- |
| TotK Recomp (github.com/valentderah/totk-pc-recomp, commit a08476d1) | Copyright (c) 2026 Valiantsin Dzerakh | `rt/boot.c`, `dispatch.c`, `dispatch.h`, `hostfn.c`, `ipc.c`, `ipc.h`, `kernel.c`, `memory.c`, `movie.c`, `platform.h`, `platform_linux.c`, `rt.h`, `services_audio.c`, `svc.c`; `rt/gfx/`: `cfg.h`, `fsr1.c`, `gfx.h`, `gfx_null.c`, `gfx_shader.c`, `host.h`, `memx.h`, `nvn_*.c`, `nvn_*.h`, `nvn_procs.inc`, `sha256.c`, `sha256.h`, `tex.h`, `tex_astc.c`, `tex_deswizzle.c`, `vk_ahead.h`, `vk_backend.c` (parts), `vk_formats.c`, `shaders/fsr_easu.comp`, `shaders/fsr_rcas.comp`; `tools/build_xlate.py`, `tools/xlate_ff/` |
| LAS Recomp (github.com/peiikai/LASRecomp, commit da35b83a) | Copyright (c) 2026 Peiikai | `rt/cpu.h`, `simd.h`, `simd_fp.h`; parts of `rt/boot.c`, `hostfn.c`, `kernel.c`, `memory.c`; `rt/gfx/tex_astc.c`, `vk_formats.c`, parts of `vk_backend.c` |
| MacNativeGames (github.com/ly05010419/MacNativeGames, commit b75be8cf) | Copyright (c) 2026 MacNativeGames contributors | parts of `rt/boot.c`, `ipc.c`, `kernel.c`, `memory.c`, `movie.c`, `services_audio.c`, `svc.c`; `rt/gfx/nvn_procs.inc` |
| d2r-mobile and its NVN front end, through MacNativeGames; the `totk_xlate` tool; nxnative's additions to the front end | Copyright (c) 2026 jhaizhou | `rt/gfx/nvn_api.h`, `nvn_api_cmd.c`, `nvn_api_core.c`, `nvn_api_obj.c`, `nvn_ext.c`, `nvn_hmap.h`, `nvn_obj.h`, `nvn_pool_index.h`, `nvn_tex.c`, `nvn_tex.h`, `tex_deswizzle.c`, parts of `vk_backend.c`; parts of `rt/kernel.c`; `tools/xlate_ff/Program.cs` |
| Ryujinx (ryujinx.app) | Copyright (c) Ryujinx Team and Contributors | the audio voice lifetime in `rt/services_audio.c`; the source lines quoted in `tools/xlate_ff/patches/` |

The licence of all of the above:

```text
Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Parts that carry their licence themselves

| Part | Copyright | Licence | Where the text is |
| :--- | :--- | :--- | :--- |
| NVN type definitions, `rt/gfx/nvn.h` | Copyright (c) 2020 h1k421 | MIT | the file's header |
| deko3d's block-linear layout, `rt/gfx/nvn_tex.c`, `nvn_tex.h` | Copyright (C) 2018-2020 fincs | zlib | the header of `nvn_tex.c` |
| AMD FidelityFX Super Resolution 1, `rt/gfx/shaders/ffx/`, and compiled into `rt/gfx/fsr_easu_comp_spv.h` and `fsr_rcas_comp_spv.h` | Copyright (c) 2021 Advanced Micro Devices, Inc.; Copyright (c) 2014 Michal Drobot (parts of `ffx_a.h`) | MIT | `rt/gfx/shaders/ffx/LICENSE.txt`, the header of `ffx_a.h` |
| AMD FidelityFX optical flow (FSR 3.1), `rt/gfx/framegen/shaders/of_*.comp` and `rt/gfx/framegen/of_*_comp_spv.h` | Copyright (C) 2026 Advanced Micro Devices, Inc. | MIT | `rt/gfx/framegen/LICENSE-FidelityFX.txt` |
| Lato Regular and Black, `rt/gfx/fonts/*.ttf`, and the atlas made from them, `rt/gfx/overlay_lato.h` | Copyright (c) 2011-2015 by tyPoland Lukasz Dziedzic, with Reserved Font Name "Lato" | SIL Open Font License 1.1 | `rt/gfx/fonts/LICENSE-Lato.txt` |
| PromptFont, `tools/ps4_buttons/promptfont.ttf` | Copyright 2018-2023, Yukari Hafner; Copyright 2011-2016, Severin Meyer | SIL Open Font License 1.1 | `tools/ps4_buttons/PROMPTFONT-LICENSE.txt` |
| Vulkan and Vulkan Video headers, `rt/gfx/third_party/` | Copyright 2014-2026 The Khronos Group Inc. | Apache-2.0 | `rt/gfx/third_party/LICENSE-Apache-2.0.txt` |

The fonts and the atlas stay under the SIL Open Font License; the MIT licence of this project does not apply to them.

## Changes to other projects

`port/live/ps4/ffrl-driver.patch` changes Mesa (RADV) as ps4-kit (github.com/iHaiDeeZ/ps4-kit) carries it. Mesa's MIT
licence covers it.
