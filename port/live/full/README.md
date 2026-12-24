# Full lifted game as one loadable library

`game_full.so` holds the whole lift in `build/lifted`: `main`, `subsdk0` and `sdk`, with their function tables. `port/live/elf_loader.c` loads it into direct memory. It is the code that the live runtime runs.

## Build

Run these commands in WSL, from the project root:

```sh
bash tools/full_build.sh ps4     # build/full/ps4/game_full.so  (PS4: -march=btver2, FreeBSD target, OpenOrbis headers)
bash tools/full_build.sh host    # build/full/host/game_full.so (Linux: the same code with -mno-sse4a)
bash port/live/full/check_full.sh          # load both libraries through elf_loader.c on Linux
bash port/live/full/check_fma.sh           # ff_fma.c against the host's FMA instruction, and its speed
```

On the PS4 the library is uploaded as `/data/FFRL/game_full.so.ffz`: the same file packed as FFZ1 (`tools/ffz_pack.py`, `port/live/rt/ffz.h`; 37% of the bytes), which `port/live/ps4/upload_manifest.sh` packs again whenever `build/full/ps4/game_full.so` changes. `port/live/ps4/full_library.c` reads it through `ff_load_module_from` and decodes it on several threads while it reads (the console's disk gives ~70 MB/s). `bash port/live/ps4/check_ffz_linux.sh` checks the reader against the raw files.

Every unit is compiled with `-march=btver2 -O1 -fno-strict-aliasing -fPIC -fno-plt -ffunction-sections -Wno-return-type -Wno-unused-label`; `-O1` is TotK's `GEN_FLAGS` level. Every lifted unit also gets `-include port/live/full/full_prelude.h` (see "Double fma" below). The chunks use `-fvisibility=hidden`. The tables keep default visibility, so their symbols are exported. The link uses `ld.lld-21 -shared -z separate-code -z max-page-size=0x4000 -z now --hash-style=sysv`.

Environment variables:
- `FULL_JOBS` sets the number of parallel compiles. The default is 12.
- `FULL_OPT` sets the optimization level. The default is `O1`.
- `FULL_HLE` (default 1): native routines, direct PLT calls and per-site dispatch for `release`; see below. 0 builds without them.
- `FULL_ORDER` (default `build/full/order.txt`, used when it exists): the link order of hot functions, one `f_<address>` per line, hottest first. `ld.lld --symbol-ordering-file` puts them together at the start of `.text` (each function has its own section, `-ffunction-sections`), so the code a frame runs shares pages and cache lines. `tools/hle/hot_order.py` writes it from `perf report --sort sym` output. Only the layout changes, never the code.
- `FULL_CONFIG` picks `release` (the default) or `profile`:
  - `release` adds `-DFF_FULL_NO_FNPROF -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables`. The prelude then turns cpu.h's `FN_ENTER` into nothing, so no function loads `g_fnprof` or calls `fnprof_hit`. The live runtime's `fnprof_hit` is an empty stub and nothing sets `g_fnprof`, so this loses nothing today.
  - `profile` keeps the `FN_ENTER` hook in every function, frame pointers (the FreeBSD target's default) and `.eh_frame`.

`-fno-plt` makes the lifted code call the runtime's imports (`rt_dispatch`, `rt_svc`, ...) with `call *sym@GOTPCREL(%rip)` instead of a call to a PLT stub that jumps through the GOT. The library then has no PLT and no JUMP_SLOT relocations, only GLOB_DAT. No code needs unwinding: the runtime is C, `kern_backtrace` walks the guest's frame chain rather than the host's, and nothing registers `.eh_frame`. `-fno-strict-aliasing` stays: the lift reads guest memory and the `Cpu` registers through differently typed pointers.

An object is reused while it is newer than its source, the runtime headers, the prelude, its HLE header and `flags.txt`. `tools/full_report.py` writes `build/full/<target>/report.txt`. The report covers segment sizes, function counts, relocations, imports by kind, where fma comes from and the configuration. It fails when the library breaks a loader rule, such as TLS, text relocations, initializers or an unsupported relocation type, and when it imports `fma`.

## Double fma

`references/totk/runtime/simd_fp.h` lowers the double FMADD family, FMLA `.2d`, FRECPS and FRSQRTS to `__builtin_elementwise_fma`. The Jaguar has no FMA instruction, so clang turns each lane into a call to libm's `fma`. The old library had 125,994 such call sites. 115k of them were the two lanes of a vector FMLA `.2d`, each pair with its shuffles and spills. Every call went through the PLT to the eboot's libc `fma` (OpenOrbis, musl's integer emulation). Float FMA never calls out: `simd_fp.h` already computes it inline in double precision (`fma_rn_s` and `fma_rn_v`).

`full_prelude.h` defines `__builtin_elementwise_fma` as a macro that chooses by operand type. A `double` goes to `ff_fma`, and a `vf64` goes to `ff_fma2`, which computes both lanes in one call. Both live in `ff_fma.c`, which is linked into the library with hidden visibility, so the calls are direct `call rel32`. The generated sources are unchanged.

`ff_fma.c` is correctly rounded. Its fast path covers round-to-nearest with operands in a range where no intermediate is subnormal or overflows. It uses Dekker's exact product (Veltkamp split), TwoSum, a round-to-odd step and one final addition (Boldo and Melquiond, 2008). The scalar fast path is 69 instructions. The two-lane path is 78 packed instructions. One packed compare chain and one branch decide whether the fast path applies, and the rounding mode is part of that test. Everything else goes to TotK's `runtime/fma.c` (musl's method), which honours the MXCSR rounding mode, DAZ and FTZ. That covers directed rounding modes, zero, subnormal, infinite and NaN operands, and results that can overflow or underflow. Two FTZ corrections make it match the FMA instruction bit for bit.

The new library calls `ff_fma` from 12,631 sites and `ff_fma2` from 56,994 sites, and never calls `fma`. Inlining the fast path at those 70k sites would add at least 10 MiB of code, so it stays out of line. The call sites got smaller instead: one call per vector instead of two, with no lane shuffles.

`bash port/live/full/check_fma.sh [millions]` builds `test_fma.c` like the host library (`-march=btver2 -mno-sse4a`, no FMA) and compares `ff_fma`, both lanes of `ff_fma2` and `ff_fmaf` bit for bit with the host's VFMADD instruction. It runs every MXCSR rounding mode with and without DAZ and FTZ, on random bit patterns, in-range and wide operands, exact-tie products with tie-breaking addends, cancellations, underflow and overflow boundaries and all triples of edge values. It then times the candidates through a function pointer. Results on the desktop Intel host (`check_fma.sh 4`):

- double: 1,025,362,944 inputs, each checked through `ff_fma` and as a lane of `ff_fma2`, with 0 mismatches.
- float: 576,281,216 inputs, with 0 mismatches.

| fma (ns per call, fast-path operands) | throughput | latency |
| --- | --- | --- |
| `ff_fma` | 5.2 | 9.5 |
| `ff_fma2`, per lane | 2.9 | |
| TotK `fma.c`, musl's integer method, built for btver2 | 7.6 | 12.8 |
| OpenOrbis libc `fma`, which the eboot linked | 12.7 | 15.4 |
| glibc's generic `fma` (`GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2`) | 8.7 | 12.7 |
| VFMADD instruction, for reference | 1.2 | 2.5 |

Each number is the median of three runs. For a vector FMLA `.2d`, the old library made two PLT calls to OpenOrbis's `fma`, about 25 ns here. The new one makes one `ff_fma2` call, about 6 ns. These timings are from a 4.8 GHz Raptor Lake, not from a Jaguar. The Jaguar has a narrower core, decodes two instructions per cycle, has slower integer multiplies and pays for moves between XMM and general registers. It should favour `ff_fma`, which uses fewer instructions, no 64-bit multiplies and no data-dependent branches, even more.

## Results (2026-12-18)

The library holds 379,619 functions:

| Module | Functions | Code (release) | Code (before release flags) |
| --- | --- | --- | --- |
| `main` | 325,211 | 353.0 MiB | 371.2 MiB |
| `subsdk0` | 13,936 | 8.9 MiB | 9.6 MiB |
| `sdk` | 40,472 | 18.5 MiB | 20.7 MiB |

The PS4 release library is 418 MiB on disk and 404 MiB in memory. That is 388.5 MiB of `.text`, 12.9 MiB of read-only data (4.2 MiB `.rodata`, 8.7 MiB `.rela.dyn`) and 2.9 MiB of RW data, with no `.bss`, `.eh_frame` or PLT. The loader reserves 406 MiB of direct memory. It has 379,634 relocations: 379,619 RELATIVE and 15 GLOB_DAT. It imports 6 symbols: `rt_dispatch`, `rt_svc`, `rt_udf`, `rt_brk`, `rt_ticks` and `rt_fpcr_rmode`.

Before these flags, the library was 455 MiB on disk and 441 MiB in memory, with 409.6 MiB of `.text` and 15.6 MiB of `.eh_frame`. It imported 9 symbols, including `fma`, `g_fnprof` and `fnprof_hit`, and had 8 PLT calls. On two sample chunks (`main_0001`, which has FMA, and `sdk_0005`), each change affected `.text` as follows:

| Change | `.text` change |
| --- | --- |
| fma prelude | -2.2%; `sdk_0005` has no double FMA |
| no `FN_ENTER` | -5.3% / -9.1% |
| `-fno-plt` | +0.7% / +1.0% (6-byte `call *GOT`; 43 of 382 `rt_dispatch` sites in `main_0001` keep the GOT entry in a register) |
| no unwind tables | none in `.text`; removes `.eh_frame` |
| `-fomit-frame-pointer` | -0.4% / -0.4%, and frees `rbp` as a register on the PS4 |

The host build defaults to no frame pointers already, and the host and PS4 libraries now differ in only 186 bytes. A full build took 16 min for the PS4 and 15 min for the host, using 14 jobs on 20 threads. On Linux, `check_full.sh` loaded each library in 1.7 s, both passed, and the host library has no SSE4a instructions.

## Native routines, direct PLT calls and per-site dispatch

`FULL_HLE=1` (the default for `release`) runs `tools/hle/hle_scan.py` before the compile. The scanner is game-independent: it reads the function starts of `build/lifted/<mod>/<mod>_table.c` and the module images, and hashes each function's code with everything a relocation or another layout changes masked out (branch targets leaving the function, ADRP/ADR, literal loads, the low 12 bits that pair with an ADRP). `tools/hle/hle_db.json` maps such signatures to *kinds* (`port/live/full/hle/hle_kinds.h`: memmove, memset, memcmp, strlen, strcmp, strncmp, memchr, strchr, strchrnul, wcslen). A function whose signature is in the database is a **native site**, and so is a `b` thunk or a PLT stub whose final target is one. Every PLT stub of the modules (`adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17`) whose GOT word holds a lifted function is a **PLT site**. The scanner writes one header per unit into `build/full/hle/` (only when its text changes, so a change recompiles only those units), `table.c` (the site table the runtime switches), `sites.json` and `report.txt`.

`full_prelude.h` turns `FN_ENTER(address)`, which the lifter puts first in every function, into that function's line of its unit header: nothing for most functions; for a native site one test of the site's byte and a tail call of `ff_hle_<kind>` (`port/live/full/hle/hle_native.c`, SSE2, page-safe reads); for a PLT site one test of the byte and of the GOT word and a tail call of the target's lift, instead of loading the GOT word and going through `rt_dispatch`. The prelude also turns `rt_dispatch(c)`, at every indirect branch of the lift, into a lookup of `c->pc` in the runtime's own dispatch table at the branch site, so each site has its own host indirect call, predicted from its own history, instead of all of them sharing the one indirect jump inside `rt_dispatch`. Until the runtime hands the library the table, and for any address it does not cover, the site calls `rt_dispatch` as before.

The runtime side is `port/live/rt/hle_ctl.c` (interface `port/live/rt/hle_abi.h`), called by `rt_boot` after every hook and reroute. Settings, all `on` by default and changeable at run time (quick menu, `settings.ini`, or `FF_HLE_NATIVE`, `FF_HLE_PLT`, `FF_HLE_DISPATCH` in the environment):
- `hle_native`: native sites. A site whose function the runtime reroutes stays off.
- `hle_plt`: PLT sites, each only while the dispatch table still sends its target to the lift it would call (a rerouted target, such as `nvnBootstrapLoader`, keeps its stub on `rt_dispatch`).
- `hle_dispatch`: the per-site lookup.

An eboot without `hle_ctl.c` still runs a library with sites: the native sites start on, the PLT sites start off and the per-site lookup has no table, so it calls `rt_dispatch`.

Cost (2026-12-20 build): `.text` 388.5 → 407.8 MiB (+5.0%; main 353.0 → 370.0, subsdk0 8.9 → 9.6, sdk 18.5 → 20.2 MiB), nearly all of it the per-site lookups; 12,278 more RELATIVE relocations (the site table); the loader reserves 426 MiB instead of 406. The FFZ grows from 163.4 to 173.4 MB.

Measured on Linux (a desktop Intel CPU, the host library's code, `perf` with `cpu-clock`, and pairs of runs started together so both see the same load from lavapipe and other work):
- Per call through the game's PLT stub or thunk, ns, sites off / sites on: `memmove` 8 B 6.1 / 2.0, 200 B 10.3 / 3.1, 16 KiB 546 / 196; `memset` 64 B 9.7 / 2.0; `memcmp` 200 B 16.9 / 6.5; `strlen` 64 B 6.5 / 4.0; `strchr` 8 B 8.9 / 2.0 (`check_hle.sh` prints all ten kinds at 8 B to 16 KiB; its "through rt_dispatch" table uses the test's own binary-search dispatch, slower than the runtime's). The site's own cost when the native routine is not taken is the `FN_ENTER` test, under 0.5 ns.
- Game thread (#53) profile with everything off: `rt_dispatch` 7.9% of its samples, the lifted libc routines 2.1%. With everything on: `rt_dispatch` gone (its lookups are inline now), native routines 1.3%. A worker that clears memory spends 34% of its samples in the lifted `memset`/`memcpy` with everything off.
- Whole game, `perf10` game thread ms/frame in a pair: all off 19.31, all on 18.48 (−4.3%); `hle_dispatch=off` 14.71 against on 14.65 (the host's indirect-branch predictors do not need the per-site lookup). The link order of `FULL_ORDER` made no difference on this host (17.20 against 16.86, within the noise of a pair).
The per-site lookup is for the Jaguar, whose indirect-branch prediction is much weaker than the host's: one `jmp` in `rt_dispatch` takes every indirect branch of the game there. Its effect has to be measured on the console, with `hle_dispatch` on and off.

Checks: `bash tools/hle/check_hle.sh` (Linux) or `bash tools/hle/check_hle_win.sh` (Windows, LLVM and MinGW) link `port/live/full/hle/test_hle.c` with the library's objects and compare, for every native site, the guest function's lift with the native routine on random cases (overlaps, page ends, every alignment): x0 and every byte of a 256 KiB area that ends at an inaccessible page. They run it with indirect branches through `rt_dispatch`, with the per-site lookup, and with every site on (the `FN_ENTER` paths), then time the three. `bash tools/hle/link_linux.sh` links the Linux runtime with these objects (`build/live-linux-hle`) for whole-game A/B runs.

Another game: lift it with the same lifter, run `hle_scan.py --learn memcpy=memmove,memset=memset,...` once with the names its SDK exports (`--learn` adds the signatures of those functions to the database; only kinds the differential test passed for that game should be learned), and build with the prelude. Signatures carry over between games that link the same SDK code.

## One library rather than one per module

TotK's `rt_dispatch_init` (`references/totk/runtime/dispatch.c`) stores each host function as a 32-bit offset from one anchor, so all lifted code must fit within 4 GiB. Separate libraries would get separate direct-memory allocations at addresses that the kernel chooses. One ET_DYN in one 2 MiB-aligned allocation meets the 4 GiB limit by construction. No module calls another directly (`external_calls` is 0 in every manifest), so splitting would gain nothing.

## Interface

The library exports these symbols:
- `ff_full_abi`, which is currently 1.
- `ff_full_module_count`.
- `int ff_full_modules(RtModule *out, int max)`, which returns TotK `RtModule` records in layout order and can be passed straight to `rt_dispatch_init`.
- For each module, TotK's `<mod>_fn_addrs`, `<mod>_fn_ptrs` and `<mod>_fn_count`.
- With `FULL_HLE=1`: `ff_full_hle_sites`, `ff_full_hle_kind_name` and `ff_full_set_dispatch` (`port/live/rt/hle_abi.h`).

Everything else is hidden. The imports are the runtime ABI; see `report.txt`.

## Load check

`test_full_load.c` loads a library with `host_direct_shim.c`. The shim enforces the PS4's write-then-execute rule and its 16 KiB `mprotect` alignment. Every import resolves to a trap stub. The test reports the relocation and import counts and the load time. It looks up each module's table by name and compares it with `ff_full_modules` and the manifest function counts. It also checks every entry: guest starts must be ascending, 4-byte aligned and inside their module, and host pointers must fall inside the image. No guest code runs. `check_full.sh` also confirms that the host library contains no SSE4a instructions.
