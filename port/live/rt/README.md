# FF Resonance live runtime (Linux first, PS4 later)

The whole lift of main, subsdk0 and sdk (build/lifted, TotK Recomp's lifter) runs on real host threads; the runtime
answers SVCs and IPC like Horizon. No recorded replay. Adapted from TotK Recomp's runtime (attribution at the top of
each file). OS code is only in `platform_linux.c` behind `platform.h`.

Build and run (WSL Ubuntu, clang-21; from the project root):

    bash port/live/rt/build_lift.sh 9      # lifted objects -> build/live-linux/obj (once, ~25 min)
    python3 port/live/rt/make_romfs_index.py input/extracted/0100606026F12000/romfs build/live-linux/romfs/romfs_index.bin
    bash port/live/rt/build_rt.sh          # runtime + link -> build/live-linux/ffrs_live
    FF_LOG=build/live-linux/run.log build/live-linux/ffrs_live [--seconds S]

Environment: `FF_TRACE=svc,ipc,fs,thread,mem|all`, `FF_IPC_LENIENT=1` (unknown IPC commands succeed),
`FF_NVN=null|park|lifted` (what nvnBootstrapLoader does; default: stop there with the run statistics),
`FF_AUDIO=wav` (audout streams to `$FF_AUDIO_DIR/audio_audoutN_M.wav`, default dir build/live-linux; else a null
sink), `FF_PAD=none` (no controller; default: player 1 is a docked Pro Controller with nothing pressed).

Service conformance test (replays the recorded hid / vi + binder parcels / audren / audout startup exchanges through
the handlers, then checks HID sampling, audout's real-time buffer release, the vsync rate and an audio renderer):

    python3 port/live/rt/make_ipc_vectors.py build/resume-bulk/init_layout.h build/live-linux/ipc_ref/conformance.bin
    FF_IPC_SELFTEST=build/live-linux/ipc_ref/conformance.bin FF_LOG=build/live-linux/selftest.log build/live-linux/ffrs_live

| file | role |
|---|---|
| main.c | options, logging, fatal errors, crash report, progress monitor |
| boot.c | module list, nn::init::Start with the rtld callbacks, DT_INITs, nnMain / nvnBootstrapLoader hooks |
| loader.c | relocated images (build/resume-bulk) at their layout bases, MOD0/dynamic, symbols |
| ffz.c / ffz.h | FFZ1 reader: LZ4-block-compressed images and game_full.so (tools/ffz_pack.py), read in 8 MiB batches and decoded on several threads; the PS4 reads `<name>.ffz` when present |
| memory.c | guest address map, heap, MapMemory stacks, alias region, QueryMemory, dynamic maps, kernel region |
| kernel.c | threads (one host thread each), locks, condvars, address arbiter, events, handles |
| svc.c | SVC entry, GetInfo, shared memory, Break, OutputDebugString, ticks |
| ipc.c / ipc.h | HIPC/CMIF/TIPC framing, domains, control requests, sm: |
| services.c | lm, apm, appletOE, aoc:u, ectx:aw, pctl*, time:u, set, set:sys, nifm:u, bsd:s, acc:u0 |
| services_hid.c | hid: Npad (docked Pro Controller on No1 once activated), 5 ms sampling thread writing the shared memory LIFOs; ssl:s |
| services_vi.c | vi:u/s/m, displays, layers, IHOSBinderDriver with an Android BufferQueue per layer, 60 Hz vsync/compositor thread |
| services_audio.c | audout:u (real-time 48 kHz streams to the host sink), audren:u (renderer advancing voices, output discarded), IAudioDevice |
| services_host.c / .h | host sinks (weak defaults a platform overrides): pad input, audio output (null/WAV), frame presenter |
| test_ipc_conformance.c, make_ipc_vectors.py | the conformance test above (FF_IPC_SELFTEST) |
| services_nv.c | nvdrv with no GPU (nvmap, GPU VA, channel whose work completes at once) |
| buttons.c | the game's button pictures as PS4 buttons, served by fs.c in place of the originals (tools/ps4_buttons) |
| menu_sound.c | the cursor's click in the Options menu, which the game leaves silent (setting menu_sound) |
| motion.c | the controller's motion as the game reads it, from the DualShock 4's sensors (setting motion) |
| fs.c | fsp-srv: RomFS IStorage from the index + extracted tree (small sequential reads go through a 512 KiB read-ahead window); save data on build/live-linux/save |
| dispatch.c, hostfn.c, cpu.h, simd*.h | from TotK Recomp: indirect-branch table, host functions, CPU state |
