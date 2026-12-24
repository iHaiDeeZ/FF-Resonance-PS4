// Runtime switches (ff_cfg.h). A key such as "render_mode" is read through the quick menu's settings (settings.c
// settings_get: a value set in the menu, else the environment FF_RENDER_MODE, on the PS4 from /data/FFRL00001/env.txt
// then /app0/env.txt, else the file /data/FFRL00001/settings.ini, build/live-linux/settings.ini on Linux), else the
// environment, else the default. settings_get is a weak reference: builds without settings.c read the environment.
//
// Keys of the performance work; "restart" = read once at start:
//   romfs_cache_mib    0 to 256 (default 160): RAM that keeps the RomFS blocks read last, so a battle does not read
//                      its map, enemies and effects from the disk again; given back when memory runs low (fs.c).
//                      Restart.
//   romfs_read_ahead   on | off (default on): the cache's list of blocks is kept between sessions (romfs_cache.bin
//                      beside the save folder); once the same area is loaded again the rest of the list is read into
//                      the cache while the game reads nothing (fs.c). Restart.
//   gfx_preset         quality | balanced | performance | ultra_performance: defaults for the three keys below
//                      (ff_cfg.h ff_preset). Restart.
//   render_mode        docked | handheld: the operation / performance mode the applet reports and the display size
//                      vi gives (services.c, services_vi.c). Restart.
//   screen_percentage  not used: the game sizes its frame from the operation mode, not from the display size it is
//                      told (a 75 % display still gave 1280x720 frames).
//   ue_device_profile  a UE device profile for -DeviceProfile= (auto: the game's choice); default
//                      Switch_Handheld_Deferred when handheld or balanced and up (handheld_profile=off: never).
//                      Restart.
//   ue_args            text appended to the RomFS UECommandLine.txt (fs.c). Restart. This shipping build reads no
//                      -ini: / -dpcvars / -ExecCmds overrides, so single cvars cannot be set (ue_cvars: not used).
//   occlusion_queries  on | off: SAMPLES_PASSED counted with Vulkan occlusion queries; off reads every query as
//                      visible (vk_backend.c). Restart (read when the first command buffer starts).
//   gfx_write_flush    lazy | eager (vk_backend.c): storage written by shaders is read back when the submission
//                      ends or a later CPU read needs it (lazy), or the submission ends after each writer (eager, the
//                      01.03 behaviour). Restart.
//   gfx_forward        on | off: with lazy, later bindings of written storage use the staging copy. Restart.
//   gfx_early_submit   microseconds of recording after which the finished passes go to the GPU while the replay
//                      records on (default 1500; 0: the GPU starts when the run ends, as up to 01.17). Restart.
//   gfx_stage_reuse    on | off: one staging copy per guest range and run for read-only bindings. Restart.
//   gfx_cmd_state      on | off: a draw records only the pipeline, descriptor set, vertex / index buffers and
//                      dynamic state that differ from the draw before it in the command buffer (default on). Restart.
//   gfx_bank_reuse     on | off: the driver banks c0 / c2 and the support buffer are staged once per run while
//                      their bytes stay the same (default on). Restart.
//   gfx_dset_reuse     on | off: a descriptor set whose writes equal an earlier one of the run (same layout) is used
//                      again instead of allocated and written (default on). Restart.
//   gfx_texel_reuse    on | off: read-only buffer textures staged once per run, and one texel view per range
//                      (default on). Restart.
//   gfx_vb_whole       on | off: a staged vertex buffer is copied whole once per run when it is at most 2x (or
//                      256 KiB more than) what the draw reads, so later draws of the same buffer reuse it (default
//                      on). Restart.
//   gfx_record_thread  on | off: the replay's Vulkan commands and descriptor sets are recorded by a second thread
//                      ("nvn-record", vk_record.h; default on); off: by the replay thread, at once. Restart.
//   gfx_copy_threads   0 to 4 (default 2): threads that make the replay's staging copies and readbacks; 0: the replay
//                      thread makes each at once (vk_backend.c cj_copy). Restart.
//   gfx_copy_stream    auto | on | off: large copies with streaming stores; auto: when a test at the start finds them
//                      no slower than memcpy (the log line "vk: staging copies"). Restart.
//   gfx_placed         auto | 0 | map | import: NVN pools the CPU and GPU share as placed GPU maps over guest memory
//                      (zero copy; on the PS4 through memory.c mem_guest_rebind), host-pointer imports (Linux
//                      lavapipe), or the copying path (0). auto picks map, else import. The PS4 gfx package sets 0
//                      until a console run confirms map. Same as FF_GFX_PLACED. Restart.
//   gfx_placed_mb      placed pool budget in MiB (default 1024; FF_GFX_PLACED_MB). Restart.
//   gfx_pipeline_threads  threads that make pipelines ahead of their draws; default: 1, 2 when the heap has room after
//                      the boot; 0: the replay thread makes each when it is drawn. Restart.
//   gfx_pipeline_skip  0 | 1 | 2: which draws may be left out while their pipeline is made: none, glowing and
//                      see-through effects (default), any object. Restart.
//   gfx_pipeline_scan  on | off: queued submissions are read ahead for the pipelines they need (default on). Restart.
//   gfx_pipeline_ahead how many pipelines a session makes because the game has loaded their shaders (default 1500;
//                      0: none; needs the package's pipelines.nxa, tools/nx2jaguar_ahead.py). Restart.
//   perf_gpu_time      on | off: GPU timestamps per submission. Restart.
//   perf_log           0 | 1 | 2: perf_stats lines: none, every 10 s, also every second (default 2). Live.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ff_cfg.h"
#include "platform.h"

const char *settings_get(const char *key, const char *def) __attribute__((weak));

const char *ff_cfg(const char *key, const char *def) {
    char env[96] = "FF_";
    size_t i = 3;
    for (const char *k = key; *k && i + 1 < sizeof env; k++) env[i++] = (char)toupper((unsigned char)*k);
    env[i] = 0;
    const char *v;
    if (settings_get) {   // (it reads the environment too, under a value set in the menu)
        v = settings_get(key, NULL);
        if (v && *v) return v;
    }
    v = plat_getenv(env);
    if (v && *v) return v;
    return def;
}

int ff_cfg_int(const char *key, int def) {
    const char *v = ff_cfg(key, NULL);
    if (!v) return def;
    char *e;
    long n = strtol(v, &e, 0);
    return e != v ? (int)n : def;
}

int ff_preset(void) {
    static int v = -1;
    if (v < 0) {
        const char *p = ff_cfg("gfx_preset", "quality");
        v = !strcasecmp(p, "ultra_performance") ? 3 : !strcasecmp(p, "performance") ? 2 : !strcasecmp(p, "balanced") ? 1 : 0;
    }
    return v;
}

int ff_handheld(void) {
    static int v = -1;
    if (v < 0) {
        const char *m = ff_cfg("render_mode", ff_preset() == 0 && ff_cfg("gfx_preset", NULL) ? "docked" : "handheld");
        v = !strcasecmp(m, "handheld");
    }
    return v;
}

const char *ff_device_profile(void) {
    const char *dp = ff_cfg("ue_device_profile", NULL);
    if (dp && *dp) return strcmp(dp, "auto") ? dp : NULL;
    if ((ff_handheld() || ff_preset() >= 1) && ff_cfg_on("handheld_profile", 1)) return "Switch_Handheld_Deferred";
    return NULL;
}

// screen_percentage is not applied: telling the game a 960x540 display (75 % of handheld) changed nothing, it still
// rendered and presented 1280x720 (Linux run q_ultra, 2026-12-19): its frame size follows the operation mode.
void ff_display_size(int *w, int *h) {
    *w = ff_handheld() ? 1280 : 1920;
    *h = ff_handheld() ? 720 : 1080;
}

int ff_cfg_on(const char *key, int def) {
    const char *v = ff_cfg(key, NULL);
    if (!v) return def;
    if (!strcmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "true") || !strcasecmp(v, "yes")) return 1;
    if (!strcmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "false") || !strcasecmp(v, "no")) return 0;
    return def;
}
