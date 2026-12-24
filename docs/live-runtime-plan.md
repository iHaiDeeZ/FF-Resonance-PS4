# Live runtime and performance plan

Compiled on 2026-12-18 from a survey of other static recompilers and a review of `references/totk` and `references/SSBU`. Paths are relative to the project root unless they say otherwise.

## How other recompilers access guest memory

None of the projects below translate guest addresses through a runtime call. Every one uses the guest address directly or adds one constant base to it.

| Project | A guest load compiles to | Source |
|---|---|---|
| TotK Recomp | `*(const u64u *)(uintptr_t)(a)` (guest address = host address). Modules are at 0x7000000000 and must stay below 2^39. Exclusive accesses are inline `__atomic` operations. | `references/totk/runtime/cpu.h:105-112`, `recomp/layout.py` |
| SSBU / WindowSmash on PS4 | The same identity mapping, already running on a PS4. Ranges are reserved with `sceKernelReserveVirtualRange` at fixed addresses. A fault handler backs 64 KiB chunks with direct memory. The write watch is mprotect on 16 KiB pages. | `references/SSBU/patches/windowsmash-ps4.patch:2570-2640` |
| N64Recomp | `*(int32_t*)(rdram + addr - 0xFFFFFFFF80000000)` | N64Recomp `include/recomp.h` |
| XenonRecomp (Xbox 360) | `bswap(*(volatile u32*)(base + addr))`. The function table sits after the image. | XenonRecomp `ppc_context.h` |
| yuzu / Ryujinx fastmem | Arena base + address. yuzu reports 15-60% gains. | yuzu "fastmem" article |

### PS4 address space

- Fixed mappings in `[0x1000000000, 2^39)` work; SSBU uses 0x6000000000-0x7800000000.
- Below 0x1000000000 belongs to the system:
  - the eboot is around 0x400000;
  - libkernel uses 0x200000000;
  - Sony modules sit at 0x800000000-0x1000000000.
- Game memory must be direct memory, about 4.5 GiB; flexible memory is about 443 MiB.
- Syscalls do not fault on our behalf, so buffers must be backed before a syscall touches them.

## Ranked speed work

1. **Inline guest memory access.**
   - Use identity mapping at the guest addresses and back it with direct memory.
   - Turn the special cases in `guest_pointer` (HID and clock pages, TLS pages, moved stacks) into real mappings.
   - Lift exclusive accesses to `__atomic` operations.
   - Today about 75% of the run time goes to address translation; v01.46 cached part of it (104 s → 46 s on Linux).
2. **-O2 builds.** These already work; host checks need `-mno-sse4a`. Fall back to -O1 for very large functions, as SSBU does.
3. **TotK register locals** (`recomp/flags.py`, `regs.py`, `vlocals.py`). They only pay off once memory accesses are inline.
4. **Indirect branches as one table load plus a tail call** (TotK `runtime/dispatch.c`), with jump tables lowered to `switch`. UE4's virtual calls depend on this.
5. **Jaguar code generation.**
   - Use `-march=btver2 -mprefer-vector-width=128`, since AVX-256 is split into two operations on Jaguar.
   - Emulate FMA through double precision; Jaguar has no FMA instruction.
   - Use hidden visibility.
   - Then add PGO; TotK measured 11-12% from it.

## Direct guest memory design (next step)

**The lifter needs no change.** It emits only `LD{n}`/`ST{n}` macros (`references/totk/recomp/lifter.py:491-545`), and `port/probe_api.h:54-95` maps them to eboot calls. Lifted startup code has about 1.57M access sites: LD64 780k, ST64 767k, LD32 115k, ST32 106k, ST128 77k and LD128 37k.

The plan:
- **`probe_api.h`:** add an `FF_DIRECT_MEMORY` branch.
  - `GPTR(a) = (uintptr_t)(a) + GUEST_BASE`, and every load and store dereferences `GPTR(a)` directly.
  - Exclusive accesses use TotK's inline `EXCL` operations on `GPTR`.
  - The checked macros remain, so the Linux replay can still compare transcripts.
- **Two lifter helpers need `GPTR()`:** `atomic()` and `casp()` in `lifter.py`, which have no sites today.
- **One offset, `GUEST_BASE = 0x80_0000_0000`, rather than full identity.** The stacks and TLS at 0x20000000-0x32000000 would collide with the low system area. The offset costs one add, measured at 2.16 ns against 1.87 ns for identity.

How each special range is handled:

| Range | Under direct mapping |
|---|---|
| Moved stacks (`map_engine_stack`, `map_worker_stack`) | Copy, as TotK's `stack_move` does (`runtime/memory.c:560-603`). Commit dst in refcounted 16 KiB chunks. |
| HID page (0x5fc1350000) | Direct memory at `GPTR(HID_BASE)`; `hid_memory` becomes a pointer to it |
| Clock page | A page the host updates; the read count stays only in the checked build |
| Read-only ranges | `sceKernelMprotect` the 16 KiB-aligned interior |
| TLS pages and guest stack | One mapping each; the arrays become pointers |
| Heap (`map_page`, 22,698 calls, 783 MiB) | Commit direct memory on `map_page`, zeroed |
| Bad addresses | A SIGSEGV handler logs `c->pc` instead of setting `memory_error` |

**Direct memory needed:** about 1.4 GiB of 4.6 GiB (modules 176 MiB, heap 783 MiB, stacks about 30 MiB, `game.so` 130-360 MiB).

**Console probe to run before building it** (an extension of `homebrew/ps4/memprobe.c`):

| Probe | Test |
|---|---|
| P1 | `sceKernelVirtualQuery` map of 0-0x100_0000_0000 |
| P2 | Reserve 512 GiB at a fixed 0x80_0000_0000; fall back to 64 GiB |
| P3 | Direct memory `MAP_FIXED` RW at `GB+0x70_0000_0000`, `GB+0x2000_0000`, and identity, with readback |
| P4 | `MAP_FIXED` at 4 KiB vs 16 KiB alignment; mprotect read-only of a 4 KiB and a 16 KiB subrange |
| P5 | One physical offset mapped RW at two addresses; check coherence |
| P6 | Unmap and remap inside a fixed mapping |
| P7 | SIGSEGV handler receives `si_addr` and can recover |
| P9 | 10^8 direct loads vs calls to `guest_load`, measured in cycles |

**Measured on Linux:**
- After the v01.46 page caching, 98% of 3.1×10⁹ accesses hit the cache.
- A cache-hit access still costs 9.5-10.5 ns, against 1.8-2.2 ns direct.
- The guest TLS and guest stack pages (1.6% of accesses) are still not cached.

## Operating-system boundary

The game reaches the SDK only through named imports. Main and subsdk0 import 1,160 symbols, and the sdk module resolves 1,123 of them: about 742 libc/libc++, 75 `nn::os`, 57 `nn::audio`, 43 `nn::fs`, 31 `nn::hid`, plus `nvnBootstrapLoader`.

Recommendation:
- **Lift the whole SDK and put the boundary at real SVCs and IPC**, as LAS Recomp does.
- **The recorded `platform_ipc` request/reply pairs** in `init_layout.h` become conformance tests.
- **Hook three things by name:**
  - `nvnBootstrapLoader` goes to TotK's NVN front end. This avoids the nvdrv ioctls and binder traffic.
  - Hot libc `mem*` and `str*` functions go to native code.
  - Later, `nn::codec` (Opus) goes to libopus.

Services seen in the startup trace:
- **sm: and system services:** sm:, lm, apm, appletOE (domain), aoc:u, ectx:aw, pctl, time:u.
- **Files and network:** fsp-srv (about 4,900 archive reads), nifm:u, bsd:s, acc:u0, ssl:s.
- **Input, graphics and audio:** hid, nvdrv (613 ioctls), vi:m/s/u with the binder, audren:u, audout:u.

SVCs seen:
- Memory: 0x02-0x06, 0x2C, 0x2D.
- Threads: 0x08-0x0F, 0x25.
- Synchronization: 0x16-0x1D.
- Other: 0x15, 0x1F, 0x21, 0x29.

## TotK components needed

| Component | Plan | Size |
|---|---|---|
| Lifter (function level, `rt_svc` emitted inline) | Lift the whole module, -O1/-O2 btver2 | L |
| `dispatch.c` | Keep the table in direct memory | S |
| `memory.c` | SSBU `ps4/memory.c` | M |
| `kernel.c` (threads and synchronization) | pthreads, address-hashed waits; drop asynchronous preemption | M |
| `svc.c`, `ipc.c` | Port as they are | S/M |
| `fs_host.c`, `romfs.c` | fsp-srv on `/app0/rom.bin`, saves in `/data/FFRS` | M |
| `ov_system.c` | Reuse its answers as IPC replies | S |
| Input | hid shared memory fed by scePad | M |
| Audio | audout:u to sceAudioOut | S |
| NVN front end (`nvn_api_*`) | Port behind the `nvnBootstrapLoader` hook | M |
| Shaders (Ryujinx translator, .NET) | Translate offline on a PC into a SPIR-V pack | L |
| Vulkan back end | ps4-kit / SSBU RADV (GCN 1.1); ASTC decoded by compute | L |
| Presentation | ps4-kit VideoOut WSI | S |

## Threads on the PS4

- **One pthread per guest thread.**
  - Priority: `448 + 4 × guest priority`.
  - Use round-robin scheduling with a starvation guard, because UE4 spin-waits.
- **Pin threads to cores by name:**
  - GameThread on core 0, RenderThread on core 1, RHIThread on core 2.
  - Workers on cores 3-5.
- **Waits and timing:**
  - Wait queues are hashed by address (SSBU's futex).
  - Timeouts use `pthread_cond_timedwait` on the monotonic clock.
  - The tick counter is rdtsc scaled to 19.2 MHz.
- **TLS and errors:**
  - Each thread gets a 0x200-byte TLS area in guest memory (IPC buffer at +0, thread object at +0x1F8).
  - Host per-thread state lives only in the eboot, because the loader does not support TLS segments.
  - `memory_error` becomes a per-thread fatal error.

## Milestones

Each milestone passes or fails on the console log, `/data/FFRS00001-launch.log`.

| | Milestone | Pass criterion |
|---|---|---|
| L0 | Identity memory: main, subsdk0 and sdk mapped at their guest addresses | The replay still matches all 1,268 lines and `PASS: UE 1080p startup` |
| L1 | SVC ABI: `rt_svc` emitted inline, all three modules lifted whole | Same transcript, plus the size and function count of `game.so` |
| L2 | Live kernel and sm, lm, apm, appletOE, time, aoc, pctl | `nnMain entered`, GameThread at priority 43 with mask 7, no unsupported IPC |
| L3 | fsp-srv | `UECommandLine.txt` read, the IoStore containers opened, about 4,900 archive reads |
| L4 | Network stubs and UE workers | RenderThread, RHIThread and at least 23 engine threads |
| L5 | hid and audio | 40 sensor starts, `audout 48000 Hz 2 ch` |
| L6 | NVN on Vulkan (RADV) | `PASS: UE 1080p startup (live)` with at least 6 flips |
| L7 | Frame loop | At least 600 flips in 20 s, no hang |
| L8 | Shaders | `0 missing` for the first scene |
| L9 | First game frame | A saved frame with at least 1,000 distinct colours |

Still unmeasured on the console:
- Whether RADV offers `VK_EXT_external_memory_host`.
- Whether direct memory can be mapped at fixed guest addresses.
- How far the 4.5 GiB of direct memory goes, shared between code, heap and GPU.

## PS4 Vulkan probe results (vkprobe 01.00, 2026-12-18)

The full log is in `docs/ps4-vkprobe-01.00.log`. Summary line: "vulkan up, present ok".

**Device**
- AMD Liverpool, RADV BONAIRE (GFX7), Mesa 26.0.8, Vulkan 1.3.335.
- One queue (graphics, compute, transfer).
- Two heaps: 1 GiB host and 2 GiB device-local, and every device-local type is also host-visible.
- maxMemoryAllocationSize 4095 MiB.

**Shader and translator settings**
- Subgroup size is fixed at 64 (size control 64..64), so the translator must be given `subgroup` 64.
- `shaderFloat64` yes, `shaderFloat16` no, `shaderInt8` yes.
- SSBO and UBO alignment are both 4.
- `storageImageWriteWithoutFormat` / `readWithoutFormat` yes.
- Geometry and tessellation yes.
- All TotK-required features are present, including dynamic rendering, sync2, EDS 1/2/3, vertex input dynamic state, GPL (fast linking), push descriptors, custom border colour, robustness2, depth clip control and transform feedback.
- Missing: conditional rendering, `index_type_uint8`, mesh shaders, fragment shader interlock.

**Formats**
- BC1–BC7 are native.
- ASTC and ETC2 are not native. A second instance with `vk_require_astc=true` reports `textureCompressionASTC_LDR` yes (Mesa's emulation), so ASTC can be enabled without a decoder of our own.
- Depth: D24 (`X8_D24`, `D24_S8`) is UNSUPPORTED. Map it to D32_SFLOAT or D32_SFLOAT_S8_UINT. D16, D32 and D16_S8 are fine.

**Memory**
- Host-pointer import (`VK_EXT_external_memory_host`) is advertised but fails (`vkAllocateMemory` -13), so use mirror mode.
- `VK_EXT_map_memory_placed` works: `sceKernelReserveVirtualRange` followed by `vkMapMemory2KHR` at that address gives CPU and GPU the same memory at the chosen address, and the probe checked that GPU writes are visible there.
- This allows NVN memory pools to be Vulkan memory mapped placed at the guest's own addresses, with no copies.

**Present**
- A headless surface with a WSI swapchain: 3 images, B8G8R8A8 1920x1080, FIFO.
- A steady 16.6 ms per frame (60 fps vsync).
- 120 + 30 frames were flipped with no failures.

## PS4 memory probe results (memprobe 01.03, 2026-12-18)

The full log is in `docs/ps4-memprobe-01.03.log`. The probe passed every test.

**Address space**
- The eboot sits at 0x400000 and its stack near 0x7eedfc000. System libraries are near 0x200000000 and 0x800000000.
- Nothing else is mapped between 0x418000 and 0x200000000, or above 0x7ef000000.
- A fixed, no-overwrite reservation of 0x1000000000 + 512 GiB succeeds. That covers the whole guest window [2^36, 2^39), so the PS4 can use the same identity map as Linux: guest address == host address, with no base add.
- A base+guest layout also works, with GUEST_BASE 0x8000000000 for up to 496 GiB; the full 512 GiB is refused (0x80020016).
- Identity reservations also succeed at 0x7000000000 (the module span, 177 MiB), the HID page 0x5fc1350000, 0x1000000000 (1 GiB) and the low stacks at 0x20000000 (288 MiB).
- `game_full.so` (406 MiB) can be mapped in the free low range below 4 GiB, for example at 0x40000000 just above the low stacks. That puts it within 4 GiB of the eboot's code, as the dispatch anchor requires.

**Mapping**
- Direct memory mapped MAP_FIXED over a reservation works, and readback was exact at all three test addresses.
- Unmapping a hole and mapping other memory into it works, and neighbours stay intact.
- MAP_FIXED over a live mapping replaces it.

**Granularity: 16 KiB**
- A 4 KiB-aligned address, physical offset or length is refused (0x80020016).
- mprotect of 4 KiB protects the whole 16 KiB page: all four 4 KiB pieces fault on store.
- So guest 4 KiB page permissions round to 16 KiB. The guest heap and allocators must treat 16 KiB as the unit, or keep 4 KiB permission checks in software where they matter.

**Aliasing**
- A second view of the same physical page is refused until `sceKernelEnableDmemAliasing` is called. After that, RW+RW views are coherent.
- An RX view of RW memory is always refused. The code is ours anyway (no JIT), so this does not matter.

**Faults**
- SIGSEGV reports the exact `si_addr` and the error code (bit 1 means write).
- A handler that calls mprotect, or maps direct memory, and then returns resumes the faulting access. So lazy mapping and fastmem-style fault handling both work.

**Speed** (Jaguar, 100M accesses each)

| Working set | Direct load (and base+guest) | Call + page table, load | Call + page table, store |
| --- | --- | --- | --- |
| 16 KiB | 1.20 ns | 5.77 ns (4.8x) | 5.77 ns |
| 1 MiB | 3.84 ns | 9.63 ns | 9.05 ns |

Direct stores take 2.40 ns. Inline direct access is the design.

**Flexible memory** was 443 MiB before and after: none of this uses the flexible budget.

## Testing in shadPS4 (2026-12-20)

shadPS4 (Windows build 620a7e1, portable `user` folder next to the exe) runs the eboot's CPU side, not its graphics.

- Setup: `user\data\FFRL\game_full.so.ffz` (a hardlink to `build/live-ps4/data/FFRL/`), `images` and `romfs` as junctions to
  the project's folders; the game folder is the ps4-kit stage (`~/ps4kit-build/build/ffrl-live-*/stage`, eboot.bin,
  sce_sys, sce_module). Logs: `user\log\shad_log.txt` and `user\data\FFRL00001\live.log`. `env.txt` in the data folder
  takes `FF_NVN=park`.
- Faults: shadPS4's Windows signal handler gives `si_addr = rip` and no error code for every exception. `on_signal`
  (platform_ps4.c) sees the fault address equal the instruction's while the code is mapped (on a console that is only
  a jump to an unmapped page) and decodes the data address from the instruction (`rt/x86_fault_addr.h`); lazy backing
  then works. `tools/test_x86_fault_addr.c` checks the decoder against 52,724 real Linux faults, and
  `check_platform_linux.sh` runs the park test with `FF_SHIM_PC_AS_ADDR=1` (the Linux shim reports faults as shadPS4
  does).
- Measured (01.05, HLE library): game_full.so.ffz loads in 0.1 s, nnMain at 2.7 s, `FF_NVN=park` runs 100 s without
  a fault.
- Graphics: not possible. RADV opens `/system/common/lib/libSceGnmDriver.sprx` with `sceKernelLoadStartModule` and
  `sceKernelDlsym` (ac_ps4_drm.c `ps4_load_gnm`); shadPS4 has no such file ("LoadSelfImage: Unimplemented type
  Null"), and past that it would get RADV's own PM4 and ACO shaders, which carry none of the Sony shader headers its
  recompiler reads. The graphics build stops with "vk: no Vulkan device".
- Found by it: the nogfx eboot did not package (`framegen_status` was a weak reference; the FSELF tool refuses an
  import no module provides). quickmenu.c now holds a weak definition.

## Lost guest writes in lazy backing (01.06 console crash, fixed in 01.07, 2026-12-20)

- Symptom: 01.06 stopped 8.4 s after start, right after the first presents. A new UEnum (ERequestStateChangeType,
  built in ConstructUEnum) had ClassPrivate = 0, and ~FObjectInitializer read [0 + 0x10] in f_700049a290.
- Cause (every eboot from 01.00 to 01.06): platform_ps4.c `back()` mapped a recycled direct-memory page at its guest
  address and cleared it afterwards. Between the two, other threads reached the page without a fault, and the memset
  wiped what they wrote. fault_around backs a 64 KiB block's other pages at the first fault, and the game's allocator
  was placing new objects at the start of such blocks. About 1 console boot in 11 hit it.
- Reproduced on Linux with the PS4 platform layer, graphics and the console's game_full.so, pinned to 2 CPUs: 6 of 9
  runs failed at the same sites. Not involved: HLE, docked mode, the GPU replay memos, the NaN guard.
- Fix: `back()` clears the page through a private view (k_map_direct without a fixed address, memset, munmap) and only
  then maps it at the guest address.
- Test: `FF_PS4_BACKING_SELFTEST=1` in check_platform_linux.sh. 8 threads write into fresh 64 KiB blocks at once,
  3000 rounds. The old order lost about 9,000 of 96,000 writes in every run; the fix loses 0.
- The console's crash.log is appended across runs: its first entry (0x104 in f_700164d350) is the 01.00 crash at 99 s.
- render_mode is read once at start (ff_cfg.c ff_handheld). The in-play switch to docked during the 01.04 run took
  effect only at the 01.06 boot, so every 01.04 run rendered 720p.
