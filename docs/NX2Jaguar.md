# NX2Jaguar engineering notes

These are working notes, newest builds first in the later part. They name captures, logs, saves and helper scripts of the test sessions that are not in this repository. To build the project, follow [BUILDING.md](BUILDING.md).

## FF Resonance profile

The working target is the Switch release with program ID 0100606026F12000, main base 0x7000000000, PS4 title FFRL00001. The guest NSO build IDs below omit zero padding.

| Module | Build ID |
| --- | --- |
| main | 84e182f72ee1da4f477804bd05b54c15 |
| subsdk0 | ab62fe8edd07a6a293f885d54359e5599ccada89 |
| sdk | 0023a1b06130cd795f7bc4613772af0af71c8cfd |

## What can move into a shared runtime

| Area | Starting point | Work before supporting another game |
| --- | --- | --- |
| Static translation | tools/full_build.sh, port/live/full, build/lifted/layout.json | Generate layout per NSO set. Check build IDs, imports, function coverage and guest PCs before loading generated code. |
| Boot and threads | port/live/rt/loader.c, dispatch.c, kernel.c, memory.c | Isolate guest addresses, TLS setup, init order and title-specific host functions. Recheck indirect calls with an independent homebrew target. |
| OS services | port/live/rt/ipc.c, fs.c, rt.h | Move RT_PROGRAM_ID, mounts and save policy into a profile. Test service responses and record unknown calls per title. |
| Graphics | port/live/rt/gfx/gfx_shader.c and vk_backend.c | Share NVN capture, pipeline recording and replay. Keep batch_depth.h, shader repairs, occlusion assumptions and handheld settings per game. |
| Host | platform_linux.c, platform_ps4.c and port/live/ps4/build.sh | Retain Linux for replay and validation. Package a separate app ID, data root, module set and cache per profile. |

The current build remains integrated with FF. The first extraction milestone is booting a second homebrew program with a distinct profile without modifying the shared runtime. Then test input, file reads, rendering and shutdown independently before attempting another commercial title.

## Capture and build cycle

Run from the project root. Set the output directory to a fresh folder when collecting a new console run.

~~~sh
python tools/nx2jaguar_sync.py <console-ip> FFRL00001 build/review/miss
python tools/make_shader_pack.py misses build/review/miss
python tools/make_shader_pack.py pack --out build/ffrs_shaders.pack
python tools/make_shader_pack.py check --pack build/ffrs_shaders.pack build/review/miss
python tools/spirv_guard_check.py --cc clang
~~~

The console log rate-limits shader failures. Inventory the complete miss directory. Preserve older shader cache entries when rebuilding. In Linux, set FF_PIPELINE_RECORD to a unique new output file for each replay or live run, with FF_XLATE_SUBGROUP=64 and the PS4 shader pack. Leave FF_PIPELINE_WARM unset to record cold runs. A warm run records only additional pipelines. Files are written on first creation, so remove stale outputs from consideration.

~~~sh
python tools/nx2jaguar_pipelines.py build/ffrl_pipelines.nxj build/live-linux/recipes{0,1,2,3,4}.bin
FFRL_VERSION=01.12 bash port/live/ps4/build.sh gfx
~~~

The NXJ1 records contain fixed pipeline state and shader keys. They are trusted local build inputs tied to the current x86-64 GKey layout. Re-record after changing its fields, shader translation or hardware feature choices. The PS4 creates native pipelines during startup. Unseen combinations still compile during play. Disable warmup with FF_PIPELINE_WARM=0. Set gfx_recycle_sets=off before startup for an allocation comparison. Recycling occurs only after a completed flush and rewrites descriptor contents.

## v01.11 baseline and v01.12 test plan

The console reported Pro hardware in Boost Mode at 2087 MHz with Neo mode off. No base console timing is available. For this run only, the 90–159 second interval covers busy rendering before a transition.

~~~sh
python tools/nx2jaguar_perf.py build/live-ps4/console-logs/v0111review/live.log --start 90 --end 159 --min-draws 350
~~~

69 samples had a median 28 FPS. 42 fell below 29 FPS. At 96–97 seconds, replay averaged 53.3 and 47.9 ms while GPU timestamps were 6.8 and 7.0 ms. The first logged miss followed this dip. That timing does not prove compilation caused it.

The final pack covers 311 historical records, 241 distinct keys. Startup and four captures provided 103 graphics and 39 compute recipes. All four Linux replays passed image comparisons and remained byte-identical against the cold Linux reference. A 55-second Linux smoke run reached 1,024 presents and identified ten startup recipes subsequently added to the pack. These are functional checks only.

Disassembly of the b30c3fef fragment stage showed a clamped interpolated alpha going directly to output. The guard now checks the original input for NaN so an undefined clamp cannot turn it opaque. The 83bb1d8e compute stage read the Z component of a 2D size in a 4x4x4 volume kernel. The packer now uses its existing 3D sampler type and three-component extent. The 074db1fe kernel needed StorageImageExtendedFormats for Rg32ui. The two repairs match exact input digests. No direct capture demonstrated that either kernel produced a black rectangle.

Compare the same attack twice and then a smoke-heavy cutscene. Separate cold startup, camera cuts and capture pauses from sustained gameplay. Use perf10 pipeline counts, compile time, recycled sets, gaps over 40 and 50 ms and maximum gap. The one-second samples are averages, not frame percentiles. Capture a broken frame and the adjacent clean frame to isolate the first divergent render pass. Check GPU waits and CPU replay separately before changing resolution or merging further draws. Preserve texture, blend, depth, query and ordering differences.

## v01.13 results and console checks

The v01.12 console reported PS4 Pro at 2088 MHz with Boost Mode active and Neo mode off. From 124.5 to 134.5 seconds, the ten one-second samples had a median 24.5 FPS. The interval averaged 601 draws and 24.5 ms of CPU replay compared with 7.6 ms GPU time. It had 194 gaps over 40 ms. At 224.7 seconds the preceding ten seconds included 3602.7 ms spent creating 13 pipelines. Frame capture pauses must be separated from gameplay.

The new runtime combines uninterrupted triangle ranges only for the audited c01f6bdf depth shader. Check the additional ranges against the D32 Linux reference, with gfx_depth_ranges=off as a control. Capturing itself disables batching to preserve individual draw inspection.

| Capture | Recorded draws | v01.13 replay draws | New range merges |
| --- | ---: | ---: | ---: |
| 005 | 641 | 577 | 64 |
| 006 | 628 | 561 | 67 |
| 007 | 214 | 197 | 17 |
| 008 | 223 | 204 | 19 |
| 009 | 219 | 200 | 19 |
| 010 | 386 | 333 | 15 |

Capture 010 also reused 38 existing instancing merges. All ten final Linux replay images matched their D32 Linux baselines byte for byte. Nine met the console image comparison threshold. In 008 the console depth buffer first shows the stray polygon in pass 5. It occludes the sky in the opaque pass and produces a sharp boundary in pass 25. Pass 5 has one indirect 53de65db draw and seven 079cc933 draws. The Linux replay has a clean image even before shader changes. The exact failing draw and the cause on hardware remain unconfirmed.

The packer adds explicit bounds checks to nine particle vertex programs and removes redundant 32-sampler arrays from five. FF_KEEP_PARTICLE_SPV=1 while packing restores their original code for comparison. All nine passed Vulkan 1.2 validation. The pack has 707 shaders and covers all 345 recorded misses. The 129 graphics and 43 compute recipes covered all ten Linux replays with no on-demand builds.

The console writes up to 512 extra recipes to /data/FFRL00001/pipeline-v1.history. A second launch loads the complete records before gameplay. FF_PIPELINE_HISTORY=0 disables local learning. FF_PIPELINE_WARM=0 disables both sources. Startup can take longer. A two-launch Linux test recovered two graphics and one compute recipes and did not grow the file on the second replay. Treat the file as local build data and change its version if the state layout changes.

Test the same route on two launches. Compare the approach to the staircase, the dialogue and repeated attacks. Check perf10 gaps and pipeline time, and inspect a new pass 5 depth capture if the artifact returns. Base PS4 hardware timing is still required.

## v01.14 combat and long-session investigation

The console supplied live.prev.log for v01.12 and live.log for v01.13. These are separate builds on a Pro running at 2087–2088 MHz in Boost Mode, with Neo mode off. No second warm v01.13 log was available.

The table uses medians of ten-second intervals with at least 340 drawn plus merged calls per frame and no gap of 400 ms or longer. These windows reduce manual capture bias. The two runs have different scenes and lengths.

| Approximate elapsed seconds | Build | Windows | FPS | CPU replay ms | GPU ms | Draws | Merged |
|---|---|---:|---:|---:|---:|---:|---:|
| 255–700 | 01.12 | 43 | 28.7 | 20.1 | 7.5 | 395 | 40 |
| 255–700 | 01.13 | 42 | 27.8 | 20.8 | 7.7 | 382 | 68 |
| 700–1200 | 01.12 | 50 | 26.9 | 22.0 | 7.9 | 396 | 40 |
| 700–1200 | 01.13 | 48 | 23.1 | 22.5 | 13.2 | 382 | 68 |
| 19000–21000 | 01.13 | 182 | 20.5 | 25.2 | 16.1 | 382 | 68 |

Between 85 and 255 seconds, all intervals together reported 11.42 seconds of pipeline creation on 01.12 and 6.98 on 01.13. The latter still spent over two seconds compiling in each of two consecutive ten-second windows. Later dips persisted with zero builds. The new profile merges 105 checksummed history records with the 172 packaged recipes and four new depth variants. The updated pack covers 351 miss reports using 713 shaders. The 281-pipeline profile trades cold startup time for less work during play. Unseen skill effects can still compile on first use.

### Video and image evidence

A console recording shows the battle command menu. Around 00:43.54 a black cross appears near the player. At 07:14.43, 07:15.24 and 07:15.54 a dark layer covers the battlefield while the interface remains intact. An earlier recording shows a rotating rectangle at 02:39.13 during an attack. The new recording alone cannot establish what happens during that attack.

* In 017 the depth buffer changes in pass 6. Isolating vertex program c579cc79 removes the streak. The new depth state keeps the motion-vector output and moves depth writes to the matching visible material. gfx_particle_depth=off disables this workaround.
* In 022 pass 29 is clean and pass 30 obscures the battlefield. Suppressing 2c5deae6 in a diagnostic replay isolated the draw. Its instance count grows from 53 in 011 to 1,482 in 022 and 10,481 in 023. The sort list contains repeated indices, out-of-range IDs and records with enormous values. A fixed cap of 128 still produced the blackout and was rejected.
* The runtime checks the exact VS/FS and field layout, then builds an ordered private list of valid unique indices. It leaves guest storage intact. The final replay retained 9 instances in 022 and 10 in 023. Some earlier smoke draws have no usable records and may disappear. gfx_sprite_bounds=off disables this mitigation. Inspect smoke retention, GPU hazards and replay time on hardware. Trace the upstream simulation and sort before generalizing the filter to other effects.
* Additional depth instancing handles the unmasked c01f6bdf vertex program and three more alpha-tested materials. In 017 the 01.13 replay submitted 400 draws and the 01.14 replay submitted 386. Compare identical recorded streams because frame capture disables batching.
* All 23 Linux replays completed without a new pipeline. 19 met the original console image threshold. The changed blackouts in 022 and 023 account for two differences. In 007 the replay now shows the scene instead of a black frame. Verify cutscene fade timing. In 008 the original PS4 polygon was already absent on Linux. No hardware FPS guarantee follows from these replays.

Run tests/check_sprite_replay.py and tests/check_replay_fastpaths.py under WSL. Validate the two generated depth modules with spirv-val targeting Vulkan 1.2.

## FF live 01.15 on 21 December 2026

* The two console logs come from Pro Boost mode. In live.log, 300.5–307.5 seconds had a median 17 FPS, 596 draws, 38.9 ms CPU replay and 6.8 ms GPU. In live.prev.log the long 01.13 run at 23101.3–23211.4 seconds also had 17 FPS, with 384 draws, 26.5 ms replay and 22.1 ms GPU. Scenes differ. Use tools/nx2jaguar_perf.py with --min-draws 150 --slow-fps 19 to locate these intervals.
* At 449.201 seconds the staging allocation returned VK_ERROR_OUT_OF_DEVICE_MEMORY and terminated the runtime. The log cannot identify the total memory consumers or an earlier transition to the title screen. Stage in 8 MiB blocks, retry exact size, drain large upload bursts outside passes and release idle blocks after 60 flushes above 24 MiB. Zero descriptors expire with the arena generation. Run tests/check_staging_pressure.py alongside both renderer tests.
* The index cache retains section bounds for combined depth draws. Repeated transforms may cross one identical vertex binding. Positive-only visibility predictions now last up to four frames. FF_GFX_PREDICT_BOXES=0 disables predictions. No extra draw reduction measured in replays of 024 and 025, where visibility history is unavailable.
* 918 shaders and 398 recipes shipped. Three more six-index motion and material shaders have bounded buffer fetches. All 34 Linux replays ran and 28 met the captured image threshold. Captures 027 and 029 show changing light shafts. Some dialogue replay shaders have invalid control sections. Final warm checks of 022, 024, 026 and 031 built zero new pipelines.
* Retest the transition after the map, battle effects and dialogue lights on hardware. Record consecutive clean and broken frames and save video before leaving the scene. No hardware frame-rate or stability result yet for 01.15.

## FF live 01.16: the console closing by itself (22 December 2026)

* Both recent console runs stopped with VK_ERROR_OUT_OF_DEVICE_MEMORY: 01.14 at 449 s ("vkAllocateMemory … failed: -2") and 01.15 at 183 s ("staging allocation failed -2", after two refused images). At exit the guest held 2870 and 2849 MiB of direct memory.
* RADV on the PS4 (mesa ac_ps4_drm.c) takes every GPU allocation from the same 4608 MiB direct memory as the guest's lazily backed pages. The back end keeps one Vulkan image per texture the game has drawn and frees it only at nvnTextureFinalize. The game's ~2.85 GiB, those images and the driver's own allocations do not fit once enough areas have loaded.
* A seven-minute Linux run (PS4 platform layer and shim, console game_full.so cce48488, console settings) showed no leak: live images stayed flat in a steady scene (1055 / 328 MiB, then 1210 / 525 MiB) and grew only with new areas; guest pages stayed flat too.
* New `mem:` line every 10 s (perf_stats.c): live images and MiB, made / freed / refused, trims, staging, guest MiB, largest free block of direct memory (sceKernelAvailableDirectMemorySize).
* New `tex_trim` (vk_backend.c) at each present: when the largest free block is under FF_GFX_TRIM_LOW_MIB (384) or an image allocation failed, it frees the least recently used images that came from guest storage, that nothing on the GPU has written (render target, copy, clear or storage binding), and that no draw has used for 30 presents. The next use makes the image again from guest storage. FF_GFX_TRIM=0 turns it off; FF_GFX_TRIM=2 trims every eligible image after 60 idle presents (a test of the remake path).
* Shader misses: the console's miss directory held 900 records; the 01.15 pack covered 733 of them, and 16 distinct shaders failed in the 01.15 log (draws skipped). build/ffrs_shaders_0116.pack has 1033 shaders and covers all 900. spirv_guard_check: 0 broken by the guard, the same pattern as 01.15's pack.
* Result on Linux before shipping: tex_trim found no candidates. Of ~390 MiB of images, 161 MiB were filled by buffer-to-texture copies (their contents exist only in the image), 155 MiB are render targets and 71 MiB came from guest storage but were written on the GPU later. Evicting images cannot relieve the console; 01.16 ships tex_trim only for its retry of failed image allocations (30 presents later) and the `mem:` diagnostics.
* An image made for a copy or clear was recorded inside an open render pass (illegal in Vulkan; earlier only on first use). tex_get now ends the pass before making an image.
* Other direct memory per allocation: RADV on the PS4 adds a 64 KiB tail (PS4_TAIL, ac_ps4_drm.c) and 16 KiB rounding to every vkAllocateMemory, and the back end makes one allocation per image (about 1,100 to 2,000 images), so 70 to 130 MiB is padding. Sub-allocating images from large blocks is the next memory step. Read the 01.16 console `mem:` lines first: 4608 MiB minus guest "taken" minus "largest free block" approximates the driver's share.

## FF live 01.23: motion controls (26 December 2026)

Motion controls did nothing: the runtime always told the game that the controller lies still.

* rt/motion.c makes a Switch controller's motion from the DualShock 4's accelerometer and gyroscope: acceleration, turns a second, the angles added up and the direction. host_input_ps4.c turns the axes and units, services_hid.c puts the state into the hid shared memory every 5 ms. While the quick menu is open the game sees a controller that keeps still. Setting motion = on | off (quick menu, Overlay, "Motion controls"; live).
* ScePadData has the acceleration first, then the angular velocity. The kit's orbis/_types/pad.h names the two the other way round, and so did this runtime; OpenOrbis's current header and shadPS4 agree on the order used now. Unproven on a console: the log's first "pad: motion:" line must say about 0 1 0 g for a controller that lies flat.
* The game itself does not seem to use motion. Unreal starts the sensors ("hid: the program reads the controller's motion"), but none of the game's input mapping contexts (IMC_*, for map, battle, menus, race and events) has a tilt, rotation rate, gravity or acceleration key. In a PC run in the overworld, 4 s of turning to the left, of shaking and of turning to the right left the picture as it was.
* FF_INPUT_SCRIPT knows SHAKE, TURNL and TURNR for tests on the PC.
* Shader pack, pipeline lists and driver cache are those of 01.22.

## FF live 01.22: the ground's pipelines (26 December 2026)

Evidence: the first console log of 01.21, 346 s long, three minutes of it one standing view. It ran at 30 fps in 256 of 337 seconds, with no memory shortage and no missing shader. The restart after a language change is not in it, so that is still untested on the console. 01.22 was not released on its own.

* What still made it stutter: the replay thread stood still 12 times for a new pipeline, 1.18 s in all, 195 ms at most. All 463 pipelines of the session are now in the list made at the start (737 in all).
* The table of pipelines made ahead has 10,862 entries now, with the 452 base passes of the ground (FLandscapeTileVertexFactory). The tool that made it is not in this repository; tools/ffrs_library.py leaves the ground's out, so they come from your own sessions.
* A material that blends is drawn in the solid pass where its pixel shader writes more than one colour: 16 of 16 recorded ones, against 119 of 119 with one colour that blend. The list of ffrs_library.py has some with the blended state, which are never used.
* FF_GFX_D24=0 gives a PC run the console's depth formats, so its history can be compared with the lists directly.
* rt/platform_ps4.c plat_dir_list: a folder listed inside another listing overwrote its buffer, so deleting nested save folders could leave files behind. Each call has its own buffer now.

## FF live 01.21: empty overworld, language change, menu click (26 December 2026)

Evidence: the 01.20 console log and three frame captures. Checked on the PC only; no 01.21 console log exists yet. The 01.20 log has about 9 minutes of play (the rest of its 10 h 41 min stands still on one screen): 30 fps in 32 of 54 ten-second samples, 24 to 29 in 17. The replay thread waited 0.76 s in all for new pipelines, 166 ms at most, against 5.2 s and 3.2 s with 01.18.

* Empty overworld: its shaders were not in the pack, so the draws were left out, in every region. The console only records a pixel shader once its vertex shader is there, so sending records back and forth finds them bit by bit. tools/ffrs_library.py now derives the maps' shaders as well (base, depth, shadow and velocity passes of all map materials and vertex factories): 6,287 translated, 0 failed. The pack has 11,756 shaders (249 MiB), covers all 1,234 records of the console, and spirv-val accepts all 5,895 new ones, with and without the NaN guard.
* Of the maps' pipelines recorded so far 260 of 270 have their shader pair derived, 239 with every field of the state. A pipeline outside the list costs a hitch at its first use, never a missing object. Without a recorded state, and so not in the list: the base pass of FLandscapeTileVertexFactory (452), about 270 of skinned meshes.
* Recipes recorded on the PC name the depth format D24 (129), the console uses D32 (130): change it before they go into the list, or the console never finds them.
* The tools that read a pack need python-lz4 for a compressed one; without it, make a second pack without --compress for them. This version's lists have 700 pipelines at the start, 10,478 in the table of those made ahead, driver-cache-more.foz 51 MB.
* Language change: the game saves its options, asks the account service to store the open users and starts itself again (nn::oe::ExecuteProgram). Command 130 of the account service answered without an object, so the game followed a null pointer; the restart was only acknowledged. Now the account manager is returned, the text the game hands to its next start goes through restart.bin in the save folder (removed at that start), and the program is started again: execv on Linux, sceSystemServiceLoadExec on the PS4. If the PS4 refuses, the game closes; the language is saved and comes with the next start.
* Tested on the PC: English to Japanese to Spanish, each with its restart, and a normal start afterwards. The restart on the console itself is untested ("restart:" and "[ps4] asking the shell" in the log).
* Menu click (rt/menu_sound.c, setting menu_sound=off): the entries of a menu are made silent and get their sound a tick after the list set its first entry. The Options list never sets one that way, so its rows stay silent. This is in the game's own code. The runtime answers GetCanPlaySound with yes when the cursor goes from one row of the Options list to another. The list a language is picked from has no click: the game never asks for one.
* make_driver_cache.sh failed at its last line when the output folder had a space in its name (corrected). The recipes for it: ffrs_library.py recipes with --states 1 --simulations.

## FF live 01.20: PS4 button pictures and the lost controller (24 December 2026)

* Button pictures: the game draws its buttons with small textures in packages of their own (/Game/UI/Textures/KeyHelp). tools/ps4_buttons/make_buttons.py draws a PS4 button for each of the 34 the Switch build uses with PromptFont (SIL Open Font License 1.1, licence beside the font) and writes them as whole packages: the original of your dump with other pixels. build.sh puts the file into the package as buttons.bin (FFRL_BUTTONS=0: without). A and B are made twice, for Cross and for Circle as the confirm button of the console.
* Serving them (rt/buttons.c, fs.c buttons_patch): the pictures lie past the end of the RomFS image, the .ucas's entry in the file table is made long enough to reach them, and the 34 block entries of the .utoc name that place, unpacked, while the game reads the table. Nothing on the disk changes and no read is slower. The sizes of the container and all 34 original entries are compared first; with other data the game keeps its own pictures and the log says so ("buttons:").
* Setting button_icons = ps4 | switch (quick menu, Overlay, "Button icons"; restart). The game's own PS4 controller data was not used: it follows the PS4's button places, so its confirm picture would be Circle while Cross confirms.
* The texts need nothing: they name actions (`<IA tag="UI_Map"/>`), never buttons, and the tutorial pictures have none.
* Lost controller: the game maps the hid shared memory while the sampling thread writes it; a controller that appeared between the copy and the switch to the mapped memory was lost for the session. The sampling thread and MapSharedMemory now take the same lock (RtShmem.lock), and the thread compares with the shared memory itself, so a lost style comes back 5 ms later. With the copy made 3 ms longer: 358 of 400 starts lost before, 0 of 400 after.
* The confirm button of the console is read when the RomFS is opened (pad_config_once), not with the first pad sample.
* The compiled pipelines, shaders and recipes are those of 01.19.

## FF live 01.19: hitches and fps drops in effect-heavy attacks (24 December 2026)

Evidence: the 01.18 console log (670 s, no crash). Hitches: 32 pipelines met for the first time were compiled while the replay thread waited, 5.2 s in total, the worst 13 in 3.2 s. Drops: the replay thread needed 20 to 27 ms a frame at 900 to 1250 draws while the GPU needed 5 to 8 ms. 23 shaders were missing, so those effects were not drawn. Console figures below are estimates until a 01.19 log exists.

* Shaders of the whole game: tools/ffrs_library.py reads the shader archives in the game's own container (74,244 shaders) and derives the vertex/pixel pairs, simulations and pipeline states of every Niagara effect. 4,670 of them are translated and in the pack (5,861 entries now). Pack version 2 is LZ4 compressed; entries are read from the file when needed (gfx_shader.c pack_entry), not held in the heap. Make it with `make_shader_pack.py pack --compress --first <boot list> --first ahead.nxj`.
* Compiled pipelines in the package: tools/driver_pc links the PS4 driver's own objects into a Linux library, compiles every recipe on the PC and packs the driver's shader cache (make_driver_cache.sh, driver-cache.foz for the boot list, driver-cache-more.foz for the predicted ones). The driver looks there first (ffrl-driver.patch); an entry is taken only under its own name. Remake it after ANY change of the driver, the pack, the recipes or the way vk_backend.c makes pipelines; build.sh stops when the files are of another driver, another pack or another recipe list, when they are not the set made together, or when the table or its -more file is missing (FFRL_CACHE_MISMATCH=1 packages anyway). FFRL_DRIVER_CACHE=0 builds without, FF_DRIVER_CACHE=0 ignores it on the console.
* Pipelines ahead of their draws: pipelines.nxa (tools/nx2jaguar_ahead.py) tells which pipelines belong to the shaders the game reads from its container (pipe_ahead.c); builder threads make them in the background (gfx_pipeline_ahead, 1500 a session, beyond that only those of programs the game has just created). Queued submissions are read ahead of their replay (scan_ahead, gfx_pipeline_scan). Nothing is made ahead when the package's compiled pipelines do not fit the console.
* A draw whose pipeline is still not there: see-through effects are left out for 60 presents, after which one pipeline in 10 presents may hold the frame (those first missed together must not all wait in one frame: tried on the PC with 1.5 s a pipeline, one freeze of 6 s before, single waits 10 presents apart after) (gfx_pipeline_skip=1, menu "New shaders": Effects late); everything else waits, and the replay thread helps building.
* Replay time: a second thread, nvn-record, makes the Vulkan calls from a ring of packets (vk_record.h, gfx_record_thread); descriptor writes go straight into packets; image, buffer, sampler and pipeline answers are kept per slot; a draw's pipeline key is kept until state it is made of changes (g_key_rev: any new code that changes such state must raise it, scan_state does too). On the PC 32 to 42 % less CPU on the replay thread.
* RomFS cache: the 256 KiB blocks read last stay in spare direct memory (romfs_cache_mib, 160), given back when memory runs low (a 32 MiB segment per present below 224 MiB of largest free block, back from 320 MiB on; the console settles at 404 MiB without the cache, so 256 MiB would already have cost a segment for good); the last session's blocks are read ahead once the same area is loaded again (romfs_read_ahead).
* Checks: eq.sh dumps passes, which turns the per-slot answers off, so the final images of all captures were compared without the dump as well (0 differ after three more frames; in the first frame the alpha of one 768x436 image depends on submission timing, in 01.18 too). A live run needs FF_PIPELINE_SLOW=200 to behave like the console; the "pipes:" line should show few "not begun". Run the host build with `setarch -R`: the program's heap can otherwise land in game_full.so's window at 0x40000000 (signal 11 in plat_close at the start, PC only).
* First console log: "the driver's shader cache (identity 9d253d0babb47ba5d40682ef0c9ba61d)" should show close to 0 not found; "pipes:" every 10 s; "recording thread" in perf10; "gap:" lines name what held up a long frame.
* Next recipe list: nx2jaguar_pipelines.py needs `--no-compute-guesses` with this pack, or 700 compute pipelines nobody has used land in the boot list.
* Package icon: port/live/ps4/icon0.png, not in the repository; supply your own (512x512, 24-bit PNG, no alpha). Without one build.sh uses the OpenOrbis sample's.
* Disk: one head serves everything. Pipelines that only file reads announced wait until the game has read nothing for 0.1 s (fs_romfs_idle); before that the first area load took 14 to 36 s instead of 5.8 s with a simulated console disk (FF_SHIM_DISK=9,108). Any new background reader must wait the same way.
* If a console log shows many pipelines "begun" or "not begun" soon after a load: raise FOZ_MEM_MAX (ffrl-driver.patch) from 8 to 32 MiB, so driver-cache-more.foz is read once instead of entry by entry. It costs 28 MiB of the C heap and changes the driver, so the cache has to be made again.
* The driver stays on the kit's Mesa commit 0ef05ef. The kit has since moved on (a5e5bcc, 8 render backends on the Pro); that has not been tried with this game.

## FF live 01.18: the console closing itself, hitches, replay time (24 December 2026)

Evidence: the 01.17 console logs. Direct memory was full about 250 s into play, an 8 MiB staging block was refused, the back end filled its 64 block slots with tiny blocks and stopped with "staging arena full". All console figures below are estimates until a 01.18 log exists.

* Memory given back: images whose storage is all zero are made without backing guest pages for them (FF_GFX_ZERO_SKIP=0 turns it off); the modules' ARM code stays in the file (platform_ps4.c plat_lazy_fill, 104 MiB; FF_LOAD_TEXT=1 loads it as before); small images share blocks (FF_GFX_IMAGE_BLOCKS=0: one allocation each); the function lookup table went from 170 to 9 MiB (dispatch.c). On Linux with the PS4 memory layer the largest free block after the same scene is 411 MiB larger.
* Staging no longer depends on what is free later: 24 + 8 MiB are taken at the start and kept, plus a spare 9 MiB block (stage_reserve). When a block is refused, stage_slow runs what is recorded and reuses the blocks; inside a draw the spare block serves it, its last MiB only for what a draw cannot go without. Copies into images go in parts of at most 8 MiB. A request that still does not fit leaves out that draw instead of ending the game.
* Guest page faults (platform_ps4.c phys_alloc, phys_wait): below 1 MiB blocks the 16 MiB reserve is opened and a trim asked for (plat_direct_low). After that pages come one by one from the system; with none left the fault waits up to 3 s, without the page lock, for the replay thread, which trims before each queue item, every 20 ms while idle and at presents (rq_low_memory, tex_trim). The last 8 MiB (PHYS_LAST) are only for the replay thread and the copy workers, which cannot wait (plat_fault_nowait); plat_direct_rearm tops them up. The driver's quarantine of freed memory is released when memory is low (ac_ps4_release_quarantine, only in FFRL's own copy of the driver).
* A 24 MiB ballast is given to the driver when one of its own allocations is refused (ac_ps4_app_give, called in ac_drm_bo_alloc), to staging, or to a waiting guest fault.
* Guest memory never touched is not read by texture uploads and staging copies (plat_run): it is zero, and a read would back it for good. About 65 MiB in the test scene.
* The driver is a private copy: ~/ffrl-mesa in WSL, from ps4-kit's Mesa plus port/live/ps4/ffrl-driver.patch, with the same build id, so the console keeps its shader cache. build.sh gfx links it when it exists. The shared ps4-kit driver is unchanged.
* Hitches: pipelines are built by one background thread; recipes are used at boot; 102 compute pipelines no session has used yet follow in the background. Quick menu, "New shaders": Wait (default) or Skip object. More builder threads (gfx_pipeline_threads) only after the console's heap figure in the "mem:" line shows room.
* Replay thread: two workers copy staging data, the GPU starts on finished passes every 1.5 ms while the rest is recorded (gfx_early_submit), storage copies inside a run are forwarded instead of ending it.
* The 0118 pack has 1128 shaders and covers all 1009 console records; spirv_guard_check: 0 broken by the guard. ffrl_pipelines_0118.nxj: 442 graphics and 187 compute recipes.
* Rewriting single hot game functions by hand was measured and dropped: the game's profile is flat and it does not limit the frame (replay and GPU do). Rebuilding the lifted library with FULL_REGS=1 and an ordered link (56 MiB smaller) is a separate later release; it needs its own long play test.
* Tests: `FF_GFX_STAGE_BLOCKS=1` never lets staging grow past 17 MiB (2: except for a capture's restore), `FF_GFX_TEST_MEM_MIB=<n>` caps graphics memory, `FF_GFX_COPY_THREADS=0`, `FF_GFX_EARLY_SUBMIT=100`. The ten test captures give byte-identical passes against 01.17 in normal use, and identical final images with staging starved.
* Shortage tests with the Linux stand-in for the PS4 memory calls: `FF_SHIM_DIRECT_MIB=1700` (only that much direct memory), `FF_SHIM_GIVE_MIB=24` (what each release of the driver's quarantine gives back), `FF_SHIM_HOLE_KIB=512` (after the first refusal no free block is larger). Without the last one free memory is always one block and the fragmented case is not seen.
* Not checked on a PC: frame rate and hitches (lavapipe runs at 2 to 4 fps), and long play through many areas.
* New log lines every 10 s: "mem:" now shows the driver's memory, the heap, the reserve and the largest ranges staged again and again (one grew from 2 to 12 MiB a frame in 01.16 while the game stood still; its source is still open).

## FF live 01.17: colour flashes, missing effects and the replay thread (22 December 2026)

Evidence: a console recording and capture_035 of 01.16, and a save in the Earth Shrine.

* Black shapes in capture_035: 108 draws skipped for shaders the pack lacked (flames, debris). The 0117 pack covers all 921 console records; a live run from the save has 0 misses.
* Green / blue / white flashes and brown screens: a shader translator bug. AstOptimizer moved a single-use load to the place its value is used, past stores to the same address. Niagara's groupshared prefix sums (compute e1a97ca4) then counted every GPU particle four times and scattered the output slots, so smoke draws read garbage rows. Fix: tools/xlate_ff/patches/0001-no-propagation-of-writable-memory-loads.patch (loads of shared, storage and image memory stay where they are).
* build_xlate.py applies tools/xlate_ff/patches after TotK's and keeps the key identity fixed (KEY_IDENTITY), so console records, use masks and pipeline recipes stay valid. After such a fix translate every record into a NEW cache (make_shader_pack.py misses <dir> --cache <new>); misses skips keys a cache already has. build/shader-cache is the corrected one, build/shader-cache-0116 the old one. 334 of 1,040 shaders changed; a control run through the old translator reproduced the old cache exactly. One affected shader without a record (b240c529) still has the old code.
* lavapipe only: its subgroups are 8 wide, so Niagara's butterfly count (bfdcb48f, steps up to 16 lanes) counts four times there and the scene still flashes on Linux with the shipped pack. build/ffrs_shaders_lptest.pack (steps of 8 and more return 0) is for Linux runs only; never ship it. With it: 0 of 120 frames glitched, sprite guard on or off, and 1056.7 of 1056.7 smoke instances valid.
* Replay thread (vk_backend.c, "Replay queue"; gfx_async / FF_GFX_ASYNC=0 turns it off, also in the quick menu): submissions, GPU waits, presents and texture / sampler registrations run in order on one host thread, at most one frame behind. On Linux the render thread went from 40-45 ms to 4-5 ms a frame. perf lines: replay, GPU wait and present are the replay thread's, "guest" the render thread's.
* shader_note hashed the code of every shader at every program bind for a log line: 16% of the replay thread on Linux. Now once per program serial.
* No console numbers yet. 01.16 there: about 20 fps, guest 8.4 + replay 31.5 + GPU wait 9.4 ms in series. Next levers: record while the GPU runs (the wait is now on the replay thread), staged bytes, descriptor sets.
* The bright yellow panel up the first corridor is the scene's lit exit (emissive plane in the base pass), not a glitch.
* Still open: about 1 GiB of direct memory not accounted for by images, staging and guest pages.
