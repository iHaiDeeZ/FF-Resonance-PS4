// The Vulkan back end of the FF Resonance graphics layer: the GfxBackend (gfx.h) under the NVN front end ported from
// TotK Recomp. Written for this port after TotK's vk_exec*.c / vk_texture.c / gfx_present.c, cut down to what gets the
// game's first frames onto the screen and image files, and kept inside the PS4's Vulkan (RADV GFX7, Vulkan 1.3, ASTC
// only through RADV's emulation, no host memory import):
//   - Pool memory is guest memory. Nothing is imported. Pools are placed (below) where the device can; for the rest,
//     every byte the GPU reads (vertices, indices, copy sources) is copied at replay time into a host-visible staging
//     arena, and every byte it writes for the CPU (texture to buffer copies) is copied back once the submission is done
//     ("mirror by copy").
//   - Textures are VkImages keyed by their storage address and description, created on first use from the storage's
//     contents (block-linear, deswizzled on the CPU) and kept in VK_IMAGE_LAYOUT_GENERAL; full barriers between
//     passes and copies. Correct first, fast later.
//   - Each submission is one run: recorded, submitted and waited for before its fence is done; the CPU-visible side
//     effects (readbacks, event signals, counter reports) are written after the GPU work of their submission. While a
//     run is recorded, the passes finished so far already go to the GPU (cb_kick, gfx_early_submit).
//   - Shaders: the game's Maxwell shaders, translated to SPIR-V by gfx_shader.c (totk_xlate, disk cache) and run with
//     their own bindings and fixed-function state ("game shaders" section below). A draw that cannot run that way is
//     skipped, counted by reason; FF_GFX_FALLBACK=debug draws it with a fixed debug shader pair (shaders/debug.vert/frag)
//     instead: attribute 0 as a clip-space position, one flat colour per game program. FF_GFX_SHADERS=0 uses the debug pair for every draw;
//     FF_GFX_DRAWS=skip skips draws (frames then hold clears and copies only), =pixels maps attribute 0 from pixels.
//     Geometry stages are not run: a program with one rendering into a 3D / array target (UE's volume slices: the
//     tonemapper's colour LUT, translucency lighting volumes) gets a layered pass, its vertex stage writing the layer
//     from the instance index (spirv_add_layer). Indirect indexed draws are replayed from their argument buffer.
//   - FF_GFX_PASS_DUMP=<frame>[,<frames>] or t<seconds>[,<frames>] writes every colour target of each pass of those
//     frames to PNG files (FF_GFX_DUMP_DIR) and logs what each draw samples ("vk: pass dump").
//   - Presents go to the platform's window when it has one (the PS4's VideoOut swapchain), and read the window texture
//     back into PNG files (FF_GFX_DUMP_DIR, default build/live-linux/frames): the first FF_GFX_DUMP_FIRST frames and
//     every FF_GFX_DUMP_EVERY-th after (5 and 60; 0 and 0 when there is a window).
// Vulkan comes from gfx_platform.h: libvulkan.so.1 through dlopen on Linux (mesa lavapipe works), ps4-kit's statically
// linked RADV on the PS4, whose WSI also gives the window presents go to (gfxp_window_*).
//
// Device setup follows what the device reports, not the platform (the PS4's RADV GFX7 is the target, see
// docs/live-runtime-plan.md "PS4 Vulkan probe results"): the translator gets the device's subgroup size (64 there);
// ASTC is sampled natively when the device reports it (RADV's own decode after vk_require_astc=true, gfxp_before_instance),
// else its uses read zero; DEPTH24 / DEPTH24_STENCIL8 use the D24 formats when the device has them, else D32_SFLOAT /
// D32_SFLOAT_S8_UINT, with 24-bit depth converted on every copy between storage and image; 8-bit indices become 16-bit;
// conditional rendering, uint8 indices and shaderFloat16 are never required.
//
// Placed pools (FF_GFX_PLACED, default on where VK_EXT_map_memory_placed is): an NVN memory pool the GPU and the CPU both
// use is backed by Vulkan memory mapped at the pool's own guest address (vkMapMemory2KHR with
// VK_MEMORY_MAP_PLACED_BIT_EXT; guest addresses are host addresses), its bytes kept. Vertex, index, storage and texel
// buffers and buffer<->texture copies then use the pool's VkBuffer directly: no staging copy, no readback, no flush after
// storage writes. Uniform buffers stay snapshots (staged at their draw, as NVN's semantics of later CPU updates need).
// CPU work in the replay (buffer copies, fills, uniform updates, snapshots) that touches a range recorded GPU work reads
// or writes waits for that work first (cb_sync, "hazards"). Pools that cannot be placed keep the copying path.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef FF_PS4
#include <dlfcn.h>
#include <malloc.h>
#endif

#include <emmintrin.h>
#ifdef __SSE4_2__
#include <nmmintrin.h>
#endif

#include "gfx.h"
#include "gfx_platform.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_tex.h"
#include "perf_stats.h"
#include "../ff_cfg.h"
#include "tex.h"
#include "vkb.h"
#include "../diag/vk_diag_decl.h"   // diag: frame capture, GPU pass timing, draw inspector (diag/vk_diag.inc at the end)

#include "framegen/framegen.h"   // frame generation hook (fg_pass_end)
#include "debug_frag_spv.h"
#include "debug_vert_spv.h"

#define VKB_DEF(n) PFN_##n n;
VKB_INSTANCE_FNS(VKB_DEF)
VKB_DEVICE_FNS(VKB_DEF)
#undef VKB_DEF

#define LOG_ONCE(...) do { static int once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) rt_log(__VA_ARGS__); } while (0)
#define VKCHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) rt_fatal("vk: %s failed: %d", #x, (int)r_); } while (0)

static VkCtx g;
static int g_up;
VkCtx *vk_ctx(void) { return g_up ? &g : NULL; }

static PlatMutex g_lock = PLAT_MUTEX_INIT;   // every back-end entry: one replay at a time
static VkCommandPool g_pool;
static VkCommandBuffer g_cb;   // the command buffer being recorded: g_cbs[g_kicked]
static VkFence g_fence;
static int g_recording;
#define KICK_MAX 8   // (each one keeps an IB and an upload buffer, 64 KiB of guard each on the PS4: 224 KiB and up)
static VkCommandBuffer g_cbs[KICK_MAX + 1];   // a run's command buffers in order (made on first use)
static int g_kicked;             // those of this run the GPU already has (cb_kick), not waited for yet; > 0 only while recording
static int g_kick_ok;            // a pass or dispatch ended since the replay loop last asked for a kick
static uint64_t g_kick_ns;       // when this command buffer was begun
static uint64_t g_kicks, g_fwd_fills;   // early submissions; clears recorded into staging a shader wrote (fwd_fill)
static VkPipelineLayout g_layout;
static VkShaderModule g_vs, g_fs;
static uint64_t g_fence_value;   // submissions done (each is waited for before submit returns)
static uint64_t g_wait_ns, g_waits, g_staged_bytes;   // GPU waits (cb_flush) and bytes copied into staging

static struct {
    uint64_t submits, ops, draws, draws_done, draws_skipped, clears, copies, presents, dumps, images, image_bytes;
    uint64_t skip_no_rt, skip_attr, skip_prim, skip_mem, window_fail, unhandled[OP_COUNT_];
    uint64_t draws_ind, draws_ind_empty;   // indirect indexed draws, those with no index or no instance
} st;

// ---------------------------------------------------------------- device
static void imem_release_pending(void);
static void stage_reserve(void);
static void ballast_take(void);
static int pick_memory(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (g.mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

// What the device has beyond Vulkan 1.3 core, as device_up found it (logged there)
static struct {
    int placed;                    // VK_EXT_map_memory_placed enabled with memoryMapPlaced
    int import;                    // else VK_EXT_external_memory_host: pools imported at their address (Linux lavapipe)
    int unmap_reserve;             // memoryUnmapReserve
    uint64_t placed_align;         // minPlacedMemoryMapAlignment / minImportedHostPointerAlignment
    int astc;                      // textureCompressionASTC_LDR (native or the driver's emulation) and FF_GFX_ASTC != 0
    int window;                    // gfxp_window_open succeeded
} dx;
static int g_direct = 1;   // FF_GFX_DIRECT=0: placed memory is still staged (placement without in-place binding)
static PFN_vkMapMemory2KHR p_map2;
static PFN_vkUnmapMemory2KHR p_unmap2;
static PFN_vkGetMemoryHostPointerPropertiesEXT p_host_props;

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static int env_off(const char *name) {
    const char *e = plat_getenv(name);
    return e && !strcmp(e, "0");
}

static void prewarm_pipelines(void);
static void device_up(void) {
    if (g_up) return;
    PFN_vkGetInstanceProcAddr gipa = gfxp_vk_loader();
    if (!gipa) rt_fatal("vk: no vkGetInstanceProcAddr");
    gfxp_before_instance();
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    PFN_vkEnumerateInstanceVersion inst_version = (PFN_vkEnumerateInstanceVersion)gipa(NULL, "vkEnumerateInstanceVersion");
    PFN_vkEnumerateInstanceExtensionProperties inst_exts =
        (PFN_vkEnumerateInstanceExtensionProperties)gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t iv = VK_API_VERSION_1_0;
    if (inst_version) inst_version(&iv);
    if (iv < VK_API_VERSION_1_3) rt_fatal("vk: the Vulkan loader offers %u.%u, 1.3 is needed", VK_API_VERSION_MAJOR(iv), VK_API_VERSION_MINOR(iv));
    // the window's instance extensions, those the instance has
    const char *want_i[8], *use_i[8];
    uint32_t nwi = gfxp_instance_extensions(want_i, 8), nui = 0;
    if (nwi) {
        VkExtensionProperties ie[128];
        uint32_t ni = 128;
        if (!inst_exts || inst_exts(NULL, &ni, ie) < 0) ni = 0;
        int all = 1;
        for (uint32_t i = 0; i < nwi; i++) {
            if (has_ext(ie, ni, want_i[i])) use_i[nui++] = want_i[i];
            else rt_log("vk: instance extension %s (for the window) is missing: no window", want_i[i]), all = 0;
        }
        if (!all) nui = 0;
    }
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ffrs_live", 1, "ffrs-gfx", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, nui, use_i};
    VKCHECK(create_instance(&ici, NULL, &g.inst));
#define VKB_LOAD(n) n = (PFN_##n)gipa(g.inst, #n); if (!n) rt_fatal("vk: no %s", #n);
    VKB_INSTANCE_FNS(VKB_LOAD)
#undef VKB_LOAD
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g.inst, &n, NULL);
    VkPhysicalDevice devs[16];
    if (n > 16) n = 16;
    vkEnumeratePhysicalDevices(g.inst, &n, devs);
    if (!n) rt_fatal("vk: no Vulkan device");
    // FF_VK_DEVICE=<index> or a name substring; else the first 1.3 device, a CPU rasterizer (lavapipe) first on Linux
    // hosts (WSL's d3d12 bridge is the other candidate there), the only one on the PS4.
    const char *want = plat_getenv("FF_VK_DEVICE");
    int pick = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        rt_log("vk: device %u: %s (type %d, Vulkan %u.%u.%u)", i, p.deviceName, (int)p.deviceType,
               VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        if (want) {
            if ((want[0] >= '0' && want[0] <= '9' && (uint32_t)atoi(want) == i) || strstr(p.deviceName, want)) pick = (int)i;
        } else if (pick < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            if (pick < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) pick = (int)i;
        }
    }
    if (pick < 0) rt_fatal("vk: no Vulkan 1.3 device%s%s", want ? " matching FF_VK_DEVICE=" : "", want ? want : "");
    g.phys = devs[pick];
    vkGetPhysicalDeviceProperties(g.phys, &g.props);
    vkGetPhysicalDeviceMemoryProperties(g.phys, &g.mem);
    // device extensions: VK_KHR_map_memory2 + VK_EXT_map_memory_placed or VK_EXT_external_memory_host (placed pools),
    // the window's. FF_GFX_PLACED: 0 off, "map" placed maps only, "import" host-pointer imports only; default: placed
    // maps where the device has them (the PS4), else imports (lavapipe; the PS4's imports fail).
    static VkExtensionProperties de[512];
    uint32_t nde = 512;
    if (vkEnumerateDeviceExtensionProperties(g.phys, NULL, &nde, de) < 0) nde = 0;
    const char *use_d[8];
    uint32_t nud = 0;
    const char *pmode = ff_cfg("gfx_placed", NULL);   // (FF_GFX_PLACED, or the quick menu's setting)
    int pm_off = pmode && (!strcmp(pmode, "0") || !strcmp(pmode, "off")), pm_map = pmode && !strcmp(pmode, "map"), pm_imp = pmode && !strcmp(pmode, "import");
    int placed_ext = !pm_off && !pm_imp && has_ext(de, nde, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME) &&
                     has_ext(de, nde, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);   // (the instance asks for 1.3: no core 1.4)
    int import_ext = !pm_off && !pm_map && !placed_ext && has_ext(de, nde, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    // Every core feature the device has is enabled (the translated shaders declare capabilities such as Float64,
    // ClipDistance, ImageQuery, StorageImageWriteWithoutFormat, DemoteToHelperInvocation; all core in 1.0-1.3), and
    // memoryMapPlaced / memoryUnmapReserve when the extension is there.
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT fpl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, placed_ext ? &fpl : NULL};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(g.phys, &f2);
    if (!f13.dynamicRendering) rt_fatal("vk: %s lacks dynamicRendering", g.props.deviceName);
    fpl.memoryMapRangePlaced = VK_FALSE;   // whole-allocation maps only
    if (placed_ext && !fpl.memoryMapPlaced) {   // the extension without the feature: not enabled
        placed_ext = 0;
        f13.pNext = NULL;
        import_ext = !pm_off && !pm_map && has_ext(de, nde, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    }
    if (placed_ext) {
        use_d[nud++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
        use_d[nud++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
    }
    if (import_ext) use_d[nud++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    if (nui) {
        const char *wd[4];
        uint32_t nwd = gfxp_device_extensions(wd, 4);
        for (uint32_t i = 0; i < nwd; i++) {
            if (has_ext(de, nde, wd[i])) use_d[nud++] = wd[i];
            else rt_log("vk: device extension %s (for the window) is missing: no window", wd[i]), nui = 0;
        }
    }
    g.feat = f2.features;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT phi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT ppl = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT,
                                                        import_ext ? &phi : NULL};
    VkPhysicalDeviceVulkan11Properties p11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
                                              placed_ext ? (void *)&ppl : import_ext ? (void *)&phi : NULL};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p11};
    vkGetPhysicalDeviceProperties2(g.phys, &p2);
    g.subgroup = p11.subgroupSize;
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, qf);
    g.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq && g.qfam == UINT32_MAX; i++)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) g.qfam = i;
    if (g.qfam == UINT32_MAX) rt_fatal("vk: no graphics queue");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g.qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, nud, use_d, NULL};
    VKCHECK(vkCreateDevice(g.phys, &dci, NULL, &g.dev));
#define VKB_LOAD(n) n = (PFN_##n)vkGetDeviceProcAddr(g.dev, #n); if (!n) rt_fatal("vk: no %s", #n);
    VKB_DEVICE_FNS(VKB_LOAD)
#undef VKB_LOAD
    if (placed_ext) {
        p_map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g.dev, "vkMapMemory2KHR");
        p_unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g.dev, "vkUnmapMemory2KHR");
        dx.placed = p_map2 && p_unmap2;
        dx.unmap_reserve = fpl.memoryUnmapReserve;
        dx.placed_align = ppl.minPlacedMemoryMapAlignment ? ppl.minPlacedMemoryMapAlignment : 4096;
    }
    if (import_ext) {
        p_host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g.dev, "vkGetMemoryHostPointerPropertiesEXT");
        dx.import = p_host_props != NULL;
        dx.placed_align = phi.minImportedHostPointerAlignment ? phi.minImportedHostPointerAlignment : 4096;
    }
    dx.astc = f2.features.textureCompressionASTC_LDR && !env_off("FF_GFX_ASTC");
    g_direct = !env_off("FF_GFX_DIRECT");
    vkGetDeviceQueue(g.dev, g.qfam, 0, &g.queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g.qfam};
    VKCHECK(vkCreateCommandPool(g.dev, &pci, NULL, &g_pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VKCHECK(vkAllocateCommandBuffers(g.dev, &cai, &g_cbs[0]));
    g_cb = g_cbs[0];
    // those of early submission now, while there is memory (cb_kick never allocates; what is missing is not used)
    if (ff_cfg_int("gfx_early_submit", 1500) > 0)
        for (int i = 1; i <= KICK_MAX; i++)
            if (vkAllocateCommandBuffers(g.dev, &cai, &g_cbs[i]) != VK_SUCCESS) { g_cbs[i] = VK_NULL_HANDLE; break; }
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VKCHECK(vkCreateFence(g.dev, &fci, NULL, &g_fence));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    VKCHECK(vkCreatePipelineLayout(g.dev, &lci, NULL, &g_layout));
    VkShaderModuleCreateInfo sci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof debug_vert_spv, debug_vert_spv};
    VKCHECK(vkCreateShaderModule(g.dev, &sci, NULL, &g_vs));
    sci.codeSize = sizeof debug_frag_spv;
    sci.pCode = debug_frag_spv;
    VKCHECK(vkCreateShaderModule(g.dev, &sci, NULL, &g_fs));
    g_up = 1;
    stage_reserve();
    ballast_take();
    // Translator answers for this device: FP64 lowered without shaderFloat64; ballots and votes span the subgroup size
    // (FF_XLATE_SUBGROUP=n overrides: a Linux run with 64 translates the PS4's RADV GFX7 shaders, wave64 there).
    uint32_t sg = g.subgroup ? g.subgroup : 32;
    const char *se = plat_getenv("FF_XLATE_SUBGROUP");
    if (se && atoi(se) > 0) sg = (uint32_t)atoi(se);
    uint32_t sgs[3] = {sg, sg, sg};
    gfx_shader_set_host(g.feat.shaderFloat64, 0, sgs, 0, 0);
    rt_log("vk: using %s (Vulkan %u.%u, driver %#x), queue family %u, subgroup %u (translator told %u), float64 %d; game "
           "shaders through the translator, debug shaders as the fallback", g.props.deviceName,
           VK_API_VERSION_MAJOR(g.props.apiVersion), VK_API_VERSION_MINOR(g.props.apiVersion), g.props.driverVersion,
           g.qfam, g.subgroup, sg, (int)g.feat.shaderFloat64);
    VkFormatProperties fx8, fd24;
    vkGetPhysicalDeviceFormatProperties(g.phys, VK_FORMAT_X8_D24_UNORM_PACK32, &fx8);
    vkGetPhysicalDeviceFormatProperties(g.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fd24);
    rt_log("vk: placed pools %s (alignment %llu, unmap-reserve %d)%s; ASTC %s; X8_D24 %s, D24S8 %s%s; shaderFloat16 %d, "
           "uint8 indices and conditional rendering not used",
           dx.placed ? "on: placed maps (VK_EXT_map_memory_placed)" : dx.import ? "on: host-pointer imports (VK_EXT_external_memory_host)"
           : placed_ext ? "off (no vkMapMemory2KHR)" : import_ext ? "off (no vkGetMemoryHostPointerPropertiesEXT)"
           : pm_off ? "off (FF_GFX_PLACED=0)" : "off (neither VK_EXT_map_memory_placed nor VK_EXT_external_memory_host)",
           (unsigned long long)dx.placed_align, dx.unmap_reserve, g_direct ? "" : ", bound staged (FF_GFX_DIRECT=0)",
           dx.astc ? "sampled as ASTC (textureCompressionASTC_LDR)" : "not sampled (reads as zero)",
           (fx8.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? "yes" : "no (D32_SFLOAT)",
           (fd24.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? "yes" : "no (D32_SFLOAT_S8_UINT)",
           env_off("FF_GFX_D24") ? " (FF_GFX_D24=0: D32 formats)" : "", (int)f12.shaderFloat16);
    if (nui) {
        GfxpVk w = {g.inst, g.phys, g.dev, g.queue, g.qfam, gipa};
        dx.window = gfxp_window_open(&w);
    }
    prewarm_pipelines();
}

// FF (replay speed): the device's format properties, asked once per format. vkGetPhysicalDeviceFormatProperties is a
// driver query (RADV and lavapipe work the answer out each time), and the replay asked it for every vertex attribute of
// every draw (vk_vertex_format, twice) and every bound image (tex_vk_format): about 24 queries a draw.
VkFormatProperties vk_format_props(VkFormat f) {
    static VkFormatProperties core[256];
    static uint8_t have[256];
    static struct { VkFormat f; VkFormatProperties p; } extra[64];
    static int nextra;
    static PlatMutex lk = PLAT_MUTEX_INIT;
    VkFormatProperties p = {0};
    if (!g.phys) return p;
    if ((uint32_t)f < 256) {
        if (__atomic_load_n(&have[f], __ATOMIC_ACQUIRE)) return core[f];
        vkGetPhysicalDeviceFormatProperties(g.phys, f, &p);
        core[f] = p;
        __atomic_store_n(&have[f], 1, __ATOMIC_RELEASE);
        return p;
    }
    plat_mutex_lock(&lk);
    for (int i = 0; i < nextra; i++)
        if (extra[i].f == f) {
            p = extra[i].p;
            plat_mutex_unlock(&lk);
            return p;
        }
    vkGetPhysicalDeviceFormatProperties(g.phys, f, &p);
    if (nextra < 64) extra[nextra].f = f, extra[nextra++].p = p;
    plat_mutex_unlock(&lk);
    return p;
}

// FF: ASTC sampled as it is (tex.h): the device reports ASTC LDR (natively or through the driver's decode) and the
// format's sampling and transfer features.
int vk_astc_native(VkFormat f) {
    if (!g_up || !dx.astc || dg_astc_force_cpu()) return 0;   // diag: diag_astc=cpu decodes on the CPU
    VkFormatProperties p = vk_format_props(f);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (p.optimalTilingFeatures & need) == need;
}

// FF: DEPTH24 / DEPTH24_STENCIL8 as Vulkan's D24 formats (vk_formats.c): when the device has them as depth attachments
// it samples and copies to, and FF_GFX_D24 is not 0; else the D32 formats with conversion.
int vk_d24_native(VkFormat f) {
    static int off = -1;
    if (!g_up) return 0;
    if (off < 0) off = env_off("FF_GFX_D24");
    if (off) return 0;
    VkFormatProperties p = vk_format_props(f);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    return (p.optimalTilingFeatures & need) == need;
}

// ---------------------------------------------------------------- staging copies on worker threads (gfx_copy_threads)
// The replay copies every guest byte the GPU reads into staging (about 20 MiB a frame) and every byte the GPU wrote
// back. On the PS4 that is about 0.5 ms a MiB on one core, a third of the replay thread's time. The copies are not
// needed before the recording is submitted, so the replay only queues them: cj_copy puts {to, from, bytes} in a ring,
// the workers and, at the end, the replay thread itself take them out, and cj_wait returns when all are done.
//   - Every vkQueueSubmit waits for them first (the macro below), so the GPU sees the same bytes as before.
//   - The bytes are read a little later than the binding was replayed; the GPU of the Switch reads them later still.
//     CPU work of the replay that writes guest memory (cpu_dst) waits first when a queued copy reads that range.
//   - Only the holder of g_lock queues and waits. Copies below CJ_MIN bytes are made at once.
// gfx_copy_threads: number of workers (default 2, 0: every copy at once on the replay thread, as before).
// Large copies use streaming stores when a short test at the start finds them no slower than memcpy (gfx_copy_stream:
// auto, on, off): the destination is read by the GPU only, so loading it into the L2 the game's threads share is waste.
typedef struct { uint8_t *d; const uint8_t *s; uint64_t n; } CJob;
#define CJ_CAP 4096u              // queued copies between two cj_waits (a full ring waits)
#define CJ_MIN 512u
#define CJ_PIECE (64ull << 10)    // larger copies are split
#define CJ_WAKE (256ull << 10)    // bytes queued before a sleeping worker is woken (a wake is a system call)
#define CJ_SPIN 300               // empty polls before a worker sleeps
static CJob g_cj[CJ_CAP];
static struct {
    _Alignas(64) uint32_t tail;   // queued so far (g_lock holder)
    uint32_t base;                // ... at the last cj_wait: the copies since then are g_cj[base..tail)
    uint64_t lo, hi, since;       // span of their sources; bytes since the last wake
    _Alignas(64) uint32_t head;   // taken so far
    _Alignas(64) uint32_t done;   // finished so far
    _Alignas(64) int sleeping;
} CJ = {.lo = ~0ull};
static int cj_threads = -1, cj_stream;   // workers (-1: not started), 1: streaming stores
static PlatMutex cj_lock = PLAT_MUTEX_INIT;
static PlatCond cj_more;

static void copy_stream(uint8_t *d, const uint8_t *s, uint64_t n) {   // n >= 64
    uint64_t lead = -(uintptr_t)d & 15;
    if (lead) memcpy(d, s, lead), d += lead, s += lead, n -= lead;
    for (; n >= 64; d += 64, s += 64, n -= 64) {
        _mm_prefetch((const char *)s + 384, _MM_HINT_NTA);
        __m128i a = _mm_loadu_si128((const __m128i *)s), b = _mm_loadu_si128((const __m128i *)(s + 16));
        __m128i c = _mm_loadu_si128((const __m128i *)(s + 32)), e = _mm_loadu_si128((const __m128i *)(s + 48));
        _mm_stream_si128((__m128i *)d, a), _mm_stream_si128((__m128i *)(d + 16), b);
        _mm_stream_si128((__m128i *)(d + 32), c), _mm_stream_si128((__m128i *)(d + 48), e);
    }
    if (n) memcpy(d, s, n);
    _mm_sfence();
}
static void copy_bytes(uint8_t *d, const uint8_t *s, uint64_t n) {
    if (n < 2048) {
        memcpy(d, s, n);
        return;
    }
    for (uint64_t k; n; d += k, s += k, n -= k)   // (guest memory never touched stays that way: plat_run)
        if (plat_run((uint64_t)(uintptr_t)s, n, &k)) memset(d, 0, k);
        else if (cj_stream && k >= 2048) copy_stream(d, s, k);
        else memcpy(d, s, k);
}

static int cj_one(void) {   // takes and makes one queued copy; 0: none queued
    uint32_t h = __atomic_load_n(&CJ.head, __ATOMIC_ACQUIRE);
    while (h != __atomic_load_n(&CJ.tail, __ATOMIC_ACQUIRE)) {
        CJob *j = &g_cj[h % CJ_CAP];   // (rewritten only after everything before it is done: then the exchange fails)
        uint8_t *d = __atomic_load_n(&j->d, __ATOMIC_RELAXED);
        const uint8_t *f = __atomic_load_n(&j->s, __ATOMIC_RELAXED);
        uint64_t n = __atomic_load_n(&j->n, __ATOMIC_RELAXED);
        if (!__atomic_compare_exchange_n(&CJ.head, &h, h + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        copy_bytes(d, f, n);
        __atomic_fetch_add(&CJ.done, 1, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

static void cj_thread(void *arg) {
    (void)arg;
    plat_fault_nowait();   // (the replay thread waits for it)
    for (int idle = 0;;) {
        if (cj_one()) { idle = 0; continue; }
        if (idle++ < CJ_SPIN) { plat_pause(); continue; }
        idle = 0;
        plat_mutex_lock(&cj_lock);
        __atomic_fetch_add(&CJ.sleeping, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&CJ.head, __ATOMIC_SEQ_CST) == __atomic_load_n(&CJ.tail, __ATOMIC_SEQ_CST))
            plat_cond_wait(&cj_more, &cj_lock);
        __atomic_fetch_sub(&CJ.sleeping, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(&cj_lock);
    }
}

static void cj_wake(void) {
    CJ.since = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // (the tail is seen before `sleeping` is read)
    if (!__atomic_load_n(&CJ.sleeping, __ATOMIC_SEQ_CST)) return;
    plat_mutex_lock(&cj_lock);
    plat_cond_signal(&cj_more);
    plat_mutex_unlock(&cj_lock);
}

static void cj_wait(void) {   // every queued copy is done when this returns
    if (CJ.base == CJ.tail) return;
    if (__atomic_load_n(&CJ.done, __ATOMIC_ACQUIRE) != CJ.tail) {
        uint64_t t0 = plat_now_ns();
        while (cj_one()) {}
        for (int i = 0; __atomic_load_n(&CJ.done, __ATOMIC_ACQUIRE) != CJ.tail; i++) {
            if (i < 4000) plat_pause();
            else plat_yield();
        }
        ff_perf.copy_wait_ns += plat_now_ns() - t0;
    }
    CJ.base = CJ.tail;
    CJ.lo = ~0ull, CJ.hi = CJ.since = 0;
}

static int cj_reads(uint64_t a, uint64_t n) {   // an unfinished copy may read [a, a+n)
    if (CJ.base == CJ.tail || a >= CJ.hi || a + n <= CJ.lo || __atomic_load_n(&CJ.done, __ATOMIC_ACQUIRE) == CJ.tail) return 0;
    for (uint32_t i = CJ.base; i != CJ.tail; i++) {
        const CJob *j = &g_cj[i % CJ_CAP];
        if (a < (uint64_t)(uintptr_t)j->s + j->n && (uint64_t)(uintptr_t)j->s < a + n) return 1;
    }
    return 0;
}
static int cj_writes(uint64_t a, uint64_t n) {   // a copy queued since the last cj_wait writes into [a, a+n)
    for (uint32_t i = CJ.base; i != CJ.tail; i++) {
        const CJob *j = &g_cj[i % CJ_CAP];
        if (a < (uint64_t)(uintptr_t)j->d + j->n && (uint64_t)(uintptr_t)j->d < a + n) return 1;
    }
    return 0;
}

// memcpy(d, s, n), finished at the next cj_wait
static void cj_copy(uint8_t *d, const uint8_t *s, uint64_t n) {
    if (cj_threads <= 0 || n < CJ_MIN) {
        copy_bytes(d, s, n);
        return;
    }
    ff_perf.copy_job_bytes += n;
    CJ.since += n;
    while (n) {
        uint64_t k = n >= 2 * CJ_PIECE ? CJ_PIECE : n;
        if (CJ.tail - CJ.base == CJ_CAP) cj_wait();
        CJob *j = &g_cj[CJ.tail % CJ_CAP];
        __atomic_store_n(&j->d, d, __ATOMIC_RELAXED);
        __atomic_store_n(&j->s, s, __ATOMIC_RELAXED);
        __atomic_store_n(&j->n, k, __ATOMIC_RELAXED);
        uint64_t a = (uint64_t)(uintptr_t)s;
        if (a < CJ.lo) CJ.lo = a;
        if (a + k > CJ.hi) CJ.hi = a + k;
        __atomic_store_n(&CJ.tail, CJ.tail + 1, __ATOMIC_RELEASE);
        ff_perf.copy_jobs++;
        d += k, s += k, n -= k;
    }
    if (CJ.since >= CJ_WAKE) cj_wake();
}

// Every submission in this file finishes the queued copies first (cb_run does it by itself, outside the GPU wait's time).
#define vkQueueSubmit(...) (cj_wait(), vkQueueSubmit(__VA_ARGS__))

// Once, with the first staging block (not written yet: the copies of the speed test go from one part to another).
static void cj_start(uint8_t *mem, uint64_t size) {
    const char *how = ff_cfg("gfx_copy_stream", "auto");
    uint64_t n = size / 4 < (2ull << 20) ? size / 4 & ~63ull : 2ull << 20, best[2] = {~0ull, ~0ull};
    if (n >= (256u << 10)) {
        memset(mem, 0, 2 * n);
        for (int i = 0; i < 6; i++) {
            uint64_t t0 = plat_now_ns();
            if (i & 1) copy_stream(mem + n, mem, n);
            else memcpy(mem + n, mem, n);
            uint64_t t = plat_now_ns() - t0;
            if (t < best[i & 1]) best[i & 1] = t;
        }
    }
    cj_stream = !strcmp(how, "on") || (strcmp(how, "off") && best[1] <= best[0] + best[0] / 16);
    int want = ff_cfg_int("gfx_copy_threads", 2);
    if (want > 4) want = 4;
    cj_threads = 0;
    if (want > 0) plat_cond_init(&cj_more);
    int up = 0;
    while (up < want && plat_thread_start(cj_thread, NULL, "gfx-copy", 256u << 10)) up++;
    cj_threads = up;
    rt_log("vk: staging copies: %d worker threads (FF_GFX_COPY_THREADS); one core copies %.0f MiB/s with memcpy, %.0f with "
           "streaming stores: %s (FF_GFX_COPY_STREAM)", up, n / 1048576.0 / (best[0] / 1e9), n / 1048576.0 / (best[1] / 1e9),
           cj_stream ? "streaming" : "memcpy");
}

#include "vk_record.h"   // the recording thread: from here on every vkCmd* on g_cb goes through it

// ---------------------------------------------------------------- staging arena (host-visible, reset per flush)
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; uint64_t size, used; unsigned idle; int keep; uint64_t bytes, stamp; } Chunk;
static Chunk g_chunks[64];
static int g_nchunks;

// Memory for images and staging goes through dev_alloc. FF_GFX_TEST_MEM_MIB=n: it runs out at n MiB (a test of the
// paths below on a PC, whose driver never refuses).
static uint64_t g_dev_bytes, g_recovers, g_recycles;
// The block no ordinary request gets: stage_slow fills it when memory is out, front to back within one operation of the
// replay (g_op_no), from its start again in the next one (everything recorded before has run by then).
static Chunk g_spare;
static uint64_t g_op_no, g_spare_op;
static int g_stage_short;   // it was needed: the arenas are given back before the next record (replay)
#define STAGE_PIECE (8ull << 20)   // copies into images are split into parts any block holds
#define SPARE_LAST (1ull << 20)    // the end of the spare block, for the small things a draw cannot go without (stage_al)
static int g_stage_must;
static int g_stage_upload;       // the request is the source of a copy into an image, recorded before the next request
static uint64_t g_spare_keep;    // the spare block up to here holds what the current draw or dispatch itself reads
uint64_t fs_cache_bytes(void) __attribute__((weak));   // fs.c: RAM that keeps RomFS blocks, given back before all else
uint64_t fs_cache_give(uint64_t want) __attribute__((weak));
int fs_cache_grow(void) __attribute__((weak));
int fs_romfs_idle(uint64_t ns) __attribute__((weak));   // the game has read nothing for that long
static _Thread_local int t_own_alloc;   // inside dev_alloc: an image or staging block, not an object of the driver
static VkResult dev_alloc(uint64_t size, uint32_t type, VkDeviceMemory *mem) {
    static uint64_t cap = 1;
    if (cap == 1) {
        const char *e = plat_getenv("FF_GFX_TEST_MEM_MIB");
        cap = e && *e ? (uint64_t)atoi(e) << 20 : 0;
    }
    if (cap && g_dev_bytes + size > cap) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, size, type};
    t_own_alloc = 1;
    VkResult res = vkAllocateMemory(g.dev, &mai, NULL, mem);
    if (res != VK_SUCCESS && fs_cache_give && fs_cache_give(~0ull)) res = vkAllocateMemory(g.dev, &mai, NULL, mem);
    t_own_alloc = 0;
    if (res == VK_SUCCESS) __atomic_add_fetch(&g_dev_bytes, size, __ATOMIC_RELAXED);
    else *mem = VK_NULL_HANDLE;
    return res;
}
static void dev_free(VkDeviceMemory mem, uint64_t size) {
    if (!mem) return;
    vkFreeMemory(g.dev, mem, NULL);
    __atomic_sub_fetch(&g_dev_bytes, size, __ATOMIC_RELAXED);
}
static int mem_recover(uint64_t want, int for_staging);

static uint64_t stage_active, stage_reserved;
static int g_stage_fixed;   // (a test: no block beyond the ones stage_reserve took)
static VkResult chunk_new(Chunk *c, uint64_t size) {
    if (g_stage_fixed == 1 || (g_stage_fixed && size <= STAGE_PIECE)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                  VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                  VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                  VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                                  VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,   // (forwarded dispatch counts)
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VKCHECK(vkCreateBuffer(g.dev, &bci, NULL, &c->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g.dev, c->buf, &mr);
    int t = pick_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t < 0) t = pick_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t < 0) rt_fatal("vk: no host-visible coherent memory");
    VkResult result = dev_alloc(mr.size, (uint32_t)t, &c->mem);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(g.dev, c->buf, NULL);
        *c = (Chunk){0};
        return result;
    }
    VKCHECK(vkBindBufferMemory(g.dev, c->buf, c->mem, 0));
    void *p;
    VKCHECK(vkMapMemory(g.dev, c->mem, 0, size, 0, &p));
    c->map = p;
    c->size = size;
    c->used = c->idle = 0;
    c->keep = 0;
    c->bytes = mr.size;
    stage_reserved += size;
    return VK_SUCCESS;
}

// Taken when the device comes up and never given back: room for a frame's ~22 MiB and the spare block. Staging then
// never depends on what is free later (the 01.17 console gave its blocks back while idle, could not get them again and
// stopped). FF_GFX_STAGE_BLOCKS=1: a test of stage_slow, with 8 MiB and the spare block and never another one (2: except
// for larger requests, which a capture's restore makes, and gone at the next reset).
static void stage_reserve(void) {
    const char *e = plat_getenv("FF_GFX_STAGE_BLOCKS");
    int small = e && (*e == '1' || *e == '2') ? *e - '0' : 0;
    if (chunk_new(&g_chunks[g_nchunks], (small ? 8ull : 24ull) << 20) == VK_SUCCESS) g_chunks[g_nchunks++].keep = 1;
    if (!small && chunk_new(&g_chunks[g_nchunks], 8ull << 20) == VK_SUCCESS) g_chunks[g_nchunks++].keep = 1;
    if (g_nchunks && cj_threads < 0) cj_start(g_chunks[0].map, g_chunks[0].size);
    if (chunk_new(&g_spare, STAGE_PIECE + SPARE_LAST) != VK_SUCCESS) g_spare = (Chunk){0};
    g_stage_fixed = small;
    rt_log("vk: %.0f MiB of staging held in %d blocks, 9 MiB of it spare", stage_reserved / 1048576.0, g_nchunks + (g_spare.map != NULL));
}

// FF: device memory the back end holds now, for perf_stats.c's "mem:" line (read without the lock: a snapshot).
static uint64_t g_img_live, g_img_live_bytes, g_img_freed, g_img_fail;
static uint64_t g_ib_bytes, g_ib_used, g_zero_images, g_zero_bytes, g_over_n, g_over_bytes, g_quarantine_back;
static uint64_t g_mem_kind[5][3];   // tex_trim's scan: images, bytes, bytes idle for 300 presents, by origin
static uint64_t g_trim_runs, g_trim_n, g_trim_bytes, g_trim_fail_seen, g_trim_scans, g_trim_last_cand;   // tex_trim
void vk_mem_text(char *buf, size_t n) {
    snprintf(buf, n, "images %llu live %.1f MiB (%llu made, %llu freed, %llu refused; trims %llu of %llu scans, last %llu candidates: %llu images, %.1f MiB), "
             "staging %.1f MiB in %d blocks, image blocks %.0f MiB holding %.0f, %llu recoveries, %llu staging recycles, "
             "%llu images from zero storage (%.0f MiB), %.0f MiB back from the quarantine, taken over %llu / %.0f MiB", (unsigned long long)g_img_live, g_img_live_bytes / 1048576.0,
             (unsigned long long)st.images, (unsigned long long)g_img_freed, (unsigned long long)g_img_fail,
             (unsigned long long)g_trim_runs, (unsigned long long)g_trim_scans, (unsigned long long)g_trim_last_cand,
             (unsigned long long)g_trim_n, g_trim_bytes / 1048576.0,
             stage_reserved / 1048576.0, g_nchunks, g_ib_bytes / 1048576.0, g_ib_used / 1048576.0,
             (unsigned long long)g_recovers, (unsigned long long)g_recycles, (unsigned long long)g_zero_images,
             g_zero_bytes / 1048576.0, g_quarantine_back / 1048576.0, (unsigned long long)g_over_n, g_over_bytes / 1048576.0);
    size_t l = strlen(buf);
    static const char *const kind[5] = {"from storage", "copied in", "rendered", "other", "written by shaders"};
    for (int k = 0; k < 5 && l < n; k++, l = strlen(buf))
        snprintf(buf + l, n - l, "%s%s %llu / %.0f MiB (%.0f idle)", k ? ", " : "; at the last scan: ", kind[k],
                 (unsigned long long)g_mem_kind[k][0], g_mem_kind[k][1] / 1048576.0, g_mem_kind[k][2] / 1048576.0);
}

// Called after the fence, readbacks, descriptor reset and view destruction.
// Keep recently used blocks mapped, including diagnostic data read after flush.
static void stage_reset(void) {
    int live = 0;
    for (int i = 0; i < g_nchunks; ++i) {
        Chunk c = g_chunks[i];
        c.idle = c.used ? 0 : c.idle + 1;
        if ((c.idle >= 60 || g_stage_fixed) && !c.keep) {
            vkUnmapMemory(g.dev, c.mem);
            vkDestroyBuffer(g.dev, c.buf, NULL);
            dev_free(c.mem, c.bytes);
            stage_reserved -= c.size;
            continue;
        }
        c.used = 0;
        g_chunks[live++] = c;
    }
    g_nchunks = live;
    stage_active = 0;
    g_spare.used = g_spare_keep = 0;
    g_stage_short = 0;
}

static uint8_t *stage_fit(uint64_t size, uint64_t align, VkBuffer *buf, uint64_t *off) {   // from the blocks there are
    for (int i = 0; i < g_nchunks; i++) {
        Chunk *c = &g_chunks[i];
        uint64_t at = (c->used + align - 1) & ~(align - 1);
        if (at <= c->size && c->size - at >= size) {
            *buf = c->buf;
            *off = at;
            c->used = at + size;
            return c->map + *off;
        }
    }
    return NULL;
}

// No block has room and no new one can be made. The recorded work runs now and what nothing uses is freed; between two
// operations that empties the blocks, inside a draw or dispatch its own staging stays. Then the spare block. NULL: the
// request is larger than anything there is.
static int g_in_op;   // (below: inside a draw or dispatch)
static uint8_t *stage_slow(uint64_t size, uint64_t align, uint64_t want, VkBuffer *buf, uint64_t *off) {
    int ran = mem_recover(want, 1);
    uint8_t *p = stage_fit(size, align, buf, off);
    if (p) return p;
    if (g_nchunks < 64 && chunk_new(&g_chunks[g_nchunks], want) == VK_SUCCESS) {
        g_nchunks++;
        return stage_fit(size, align, buf, off);
    }
    g_stage_short = 1;
    if (ran) {   // (every copy recorded so far has run: the sources of uploads are done with, the draw's own data is not)
        if (g_spare_op != g_op_no) g_spare_keep = 0, g_spare_op = g_op_no;
        g_spare.used = g_spare_keep;
    }
    uint64_t at = (g_spare.used + align - 1) & ~(align - 1);
    if (!g_spare.map || at + size > g_spare.size - (g_stage_must ? 0 : SPARE_LAST)) return NULL;
    g_recycles++;
    *buf = g_spare.buf, *off = at;
    g_spare.used = at + size;
    if (!g_stage_upload) g_spare_keep = g_spare.used;
    return g_spare.map + at;
}

// size bytes of staging at an `align` multiple (a power of two, at least 16): buffer, offset in it and the host
// pointer. NULL only when memory is out and the request larger than the blocks held.
static uint8_t *stage_try(uint64_t size, uint64_t align, VkBuffer *buf, uint64_t *off) {
    if (align < 16) align = 16;
    size = (size + 15) & ~15ull;
    ff_perf.staged_bytes += size;
    stage_active += size;
    uint8_t *p = stage_fit(size, align, buf, off);
    if (p) return p;
    uint64_t want = size > (8ull << 20) ? size : 8ull << 20;
    if (g_nchunks == 64 || chunk_new(&g_chunks[g_nchunks], want) != VK_SUCCESS) {
        p = stage_slow(size, align, want, buf, off);
        static uint64_t lost;
        if (!p && (lost++ < 20 || !(lost & (lost - 1))))
            rt_log("vk: no staging for %.1f MiB (%.1f MiB in %d blocks): what needs it is left out", size / 1048576.0,
                   stage_reserved / 1048576.0, g_nchunks);
        return p;
    }
    g_nchunks++;
    if (stage_reserved > (40ull << 20))
        rt_log("vk: staging grew to %llu KiB, active %llu KiB, request %llu KiB",
               (unsigned long long)(stage_reserved >> 10), (unsigned long long)(stage_active >> 10),
               (unsigned long long)(size >> 10));
    if (cj_threads < 0) cj_start(g_chunks[g_nchunks - 1].map, g_chunks[g_nchunks - 1].size);
    return stage_fit(size, align, buf, off);
}
static uint8_t *stage_upload(uint64_t size, VkBuffer *buf, uint64_t *off) {
    g_stage_upload = 1;
    uint8_t *p = stage_try(size, 16, buf, off);
    g_stage_upload = 0;
    return p;
}
static uint8_t *stage_al(uint64_t size, uint64_t align, VkBuffer *buf, uint64_t *off) {
    g_stage_must = 1;
    uint8_t *p = stage_try(size, align, buf, off);
    g_stage_must = 0;
    if (!p)
        rt_fatal("vk: staging allocation failed, request %llu active %llu reserved %llu blocks %d", (unsigned long long)size,
                 (unsigned long long)stage_active, (unsigned long long)stage_reserved, g_nchunks);
    return p;
}

static uint8_t *stage(uint64_t size, VkBuffer *buf, uint64_t *off) { return stage_al(size, 16, buf, off); }

// ---------------------------------------------------------------- command buffer and the deferred CPU work
// conv: 0 copy; 1 D32_SFLOAT depth to NVN DEPTH24 storage words (row_bytes a multiple of 4)
typedef struct { uint8_t *dst; const uint8_t *src; uint64_t rows, row_bytes, dst_pitch, src_pitch; int conv; } Readback;
static Readback *g_rb;
static int g_nrb, g_caprb;
typedef struct { uint32_t op; const void *a; } Deferred;   // OP_SIGNAL_EVENT / OP_REPORT_COUNTER payloads, valid while
static Deferred *g_def;                                     // the recording copies live (until the next sweep)
static int g_ndef, g_capdef;

// NVN DEPTH24 storage (depth in bits 0-23, unorm) <-> D32_SFLOAT, for devices without D24 (tex.h d24)
static void d24_to_float(uint8_t *p, uint64_t bytes) {
    for (uint64_t i = 0; i + 4 <= bytes; i += 4) {
        uint32_t u;
        memcpy(&u, p + i, 4);
        float f = (float)(u & 0xffffffu) / 16777215.0f;
        memcpy(p + i, &f, 4);
    }
}
static void float_to_d24(uint8_t *dst, const uint8_t *src, uint64_t bytes) {
    for (uint64_t i = 0; i + 4 <= bytes; i += 4) {
        float f;
        memcpy(&f, src + i, 4);
        f = f > 0 ? (f < 1 ? f : 1) : 0;   // (NaN to 0)
        uint32_t u = (uint32_t)(f * 16777215.0f + 0.5f);
        memcpy(dst + i, &u, 4);
    }
}

// ---- FF: the SAMPLES_PASSED counter (nvnCommandBufferResetCounter / ReportCounter NVN_COUNTER_TYPE_SAMPLES_PASSED).
// UE5's occlusion culling draws primitives' bounding boxes between counter reports and hides what reported no samples
// (the next frame draws only its box again). Every report used to read 0, so whatever UE tests that way (characters,
// enemies, props) was never drawn. The counter (samples passed since the last reset) is kept with Vulkan occlusion
// queries: once the game uses it, every pass runs inside a query, split at each reset / report; a report sums the
// queries since the reset (plus what earlier recordings counted) after the recording ran, before the events signal.
#define OCC_QCAP 8192u
static VkQueryPool g_occ_pool;
static uint32_t g_occ_n, g_occ_dirty;   // queries used in this recording; to reset before the next one
static int g_occ_on, g_occ_open, g_occ_full;
static uint32_t g_occ_seg0;             // first query of this recording counted since the reset
static uint64_t g_occ_carry;            // samples since the reset counted by earlier recordings
typedef struct { uint64_t addr, carry; uint32_t seg0, seg1; int full; uint32_t ordinal; int box, predicted; } OccRep;
// UE box queries are visibility hints. An optional bounded positive prediction can
// cause extra work, never a false occlusion. Never predict from a predicted result.
#define OCC_HISTORY 2048
static struct { uint64_t frame; int visible; } occ_history[OCC_HISTORY];
static uint32_t occ_ordinal;
static int occ_fresh, occ_box, occ_predicted;

static OccRep *g_occ_rep;
static int g_nocc_rep, g_capocc_rep;
static uint64_t g_occ_reports, g_occ_visible;   // reports written, and those with samples (stats)

// Start on the first draw only. Clears and empty reset/report spans produce no samples.
static void occ_open(void) {
    if (!g_occ_on || !g_occ_pool || g_occ_open) return;
    if (g_occ_n >= OCC_QCAP) { g_occ_full = 1; return; }
    vkCmdBeginQuery(g_cb, g_occ_pool, g_occ_n, 0);
    occ_fresh = 0;
    g_occ_open = 1;
    ff_perf.occ_queries++;
}
static void occ_close(void) {
    if (!g_occ_open) return;
    vkCmdEndQuery(g_cb, g_occ_pool, g_occ_n++);
    g_occ_open = 0;
}

static void occ_reset(void) {   // replay of a reset (GPU order)
    if (!g_occ_on) {
        g_occ_on = 1;
        if (!g_occ_pool) rt_log("vk: SAMPLES_PASSED counters are not available (no query pool): reports read as visible");
    }
    occ_close();
    occ_fresh = 1;
    occ_box = occ_predicted = 0;
    g_occ_carry = 0, g_occ_seg0 = g_occ_n, g_occ_full = 0;
}
static void occ_report(uint64_t addr) {   // replay of a report: written after the recording ran (occ_resolve)
    if (!g_occ_on) occ_reset();
    occ_close();
    if (g_nocc_rep == g_capocc_rep)
        g_occ_rep = realloc(g_occ_rep, sizeof *g_occ_rep * (size_t)(g_capocc_rep = g_capocc_rep ? g_capocc_rep * 2 : 256));
    g_occ_rep[g_nocc_rep++] = (OccRep){addr, g_occ_carry, g_occ_seg0, g_occ_n, g_occ_full || !g_occ_pool, occ_ordinal++, occ_box, occ_predicted};
    occ_box = occ_predicted = 0;
    occ_fresh = 0;
}

// After the recording ran (cb_run): the reports' values, and what this recording counted since the reset carried on.
static const uint8_t *guest_src(uint64_t addr, uint64_t size);
#ifdef FF_PS4
enum { g_occ_nowait = 0 };
#else
static int g_occ_nowait;   // (FF_DIAG_REPLAY_NOGPU, vk_diag_replay.inc)
static int g_diag_loop;    // (FF_DIAG_REPLAY_LOOP's timed frames)
#endif
static void occ_resolve(void) {
    static uint64_t *res;
    static uint32_t capres;
    uint32_t n = g_occ_n;
    if (n && capres < n) res = realloc(res, sizeof *res * (size_t)(capres = OCC_QCAP));
    if (n && vkGetQueryPoolResults(g.dev, g_occ_pool, 0, n, sizeof *res * n, res, sizeof *res,
                                   VK_QUERY_RESULT_64_BIT | (g_occ_nowait ? 0 : VK_QUERY_RESULT_WAIT_BIT)) != VK_SUCCESS) {
        LOG_ONCE("vk: occlusion query results not available: SAMPLES_PASSED reports read as visible");
        for (uint32_t i = 0; i < n; i++) res[i] = 1;
    }
    for (int i = 0; i < g_nocc_rep; i++) {
        const OccRep *r = &g_occ_rep[i];
        uint64_t v = r->carry + (r->full ? 1u << 20 : 0);
        for (uint32_t q = r->seg0; q < r->seg1 && q < n; q++) v += res[q];
        // Only a real, isolated probe establishes visibility. Predictions never extend it.
        if (!r->predicted && r->ordinal < OCC_HISTORY) {
            occ_history[r->ordinal].frame = st.presents;
            occ_history[r->ordinal].visible = r->box && v && !r->full && r->seg1 == r->seg0 + 1 && !r->carry;
        }
        g_occ_reports++, g_occ_visible += v != 0;
        if (!guest_src(r->addr, 16)) continue;
        uint64_t rec[2] = {v, (uint64_t)((unsigned __int128)kern_now_ns() * 12 / 625)};
        memcpy((void *)(uintptr_t)r->addr, rec, sizeof rec);
    }
    g_nocc_rep = 0;
    for (uint32_t q = g_occ_seg0; q < n; q++) g_occ_carry += res[q];
    if (g_occ_full) g_occ_carry += 1u << 20;
    g_occ_seg0 = 0, g_occ_full = 0;
    g_occ_dirty = n;
    g_occ_n = 0;
}

// GPU time of each submission (perf_stats.c): a timestamp at the start and the end of each of the run's command buffers
static VkQueryPool g_ts_pool;
static int g_ts_state;   // 0 not tried, 1 on, -1 off (no timestamps on the queue, or FF_PERF_GPU_TIME=0)

// FF (replay speed): what the command buffer has bound and set for the game's draws, so that a draw only records the
// state that differs from the draw before it (gfx_cmd_state, default on: about 25 vkCmdSet* / binds a draw before).
// Every game pipeline has the same dynamic state list (gpipe_get), so binding one keeps the rest; cb_begin and the
// debug shaders' pipelines (fewer dynamic states) clear it. The vertex buffers are bound again after a pipeline bind:
// lavapipe (Mesa 26.0 lvp_execute.c, handle_graphics_pipeline) rebuilds its vertex elements from the new pipeline but
// keeps each element's stride from the old one when strides are dynamic, and only vkCmdBindVertexBuffers2 sets them
// again (cutscene geometry and velocity smeared, diagnostics capture c12, 2026-12-20). RADV keeps them; the bind is
// cheap either way. Other code that records a graphics pipeline, vertex or index buffers or dynamic state into g_cb
// (a hook) must set D.valid = 0 after it.
static struct {
    int valid;
    VkPipeline pipe;
    VkViewport vp;
    VkRect2D sc;
    int topo, restart, cull, front, dt, dw, dcmp, dbt, st, dbe, rd;
    float db[2], bias[3], bc[4];
    uint32_t sop[2][4], cmask[2], wmask[2], ref[2];
    uint32_t vb_valid;
    VkBuffer vb[17];
    VkDeviceSize voff[17], vstr[17];
    VkBuffer ib;
    VkDeviceSize ioff;
    int itype;
} D;
static int cmd_state_on(void) {
    static int v = -1;
    if (v < 0) v = ff_cfg_on("gfx_cmd_state", 1);
    return v;
}
static int dyn_new(int keep, void *slot, const void *v, size_t n) {
    if (keep && !memcmp(slot, v, n)) return 0;
    memcpy(slot, v, n);
    return 1;
}
#define DYN_NEW(keep, f, v) dyn_new((keep), &D.f, &(v), sizeof D.f + 0 * sizeof(char[sizeof D.f == sizeof(v) ? 1 : -1]))
static void cb_begin(void) {
    if (g_recording) return;
    rc_begin(g_cb);
    g_recording = 1;
    g_kick_ns = plat_now_ns(), g_kick_ok = 0;
    D.valid = 0;   // (a new command buffer: no state)
    if (!g_ts_state) {
        g_ts_state = -1;
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, NULL);
        VkQueueFamilyProperties qp[16];
        if (nq > 16) nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, qp);
        if (g.qfam < nq && qp[g.qfam].timestampValidBits && g.props.limits.timestampPeriod > 0 &&
            ff_cfg_on("perf_gpu_time", 1)) {
            VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP,
                                        2 * (KICK_MAX + 1), 0};
            if (vkCreateQueryPool(g.dev, &qi, NULL, &g_ts_pool) == VK_SUCCESS) g_ts_state = 1;
        }
        rt_log("vk: GPU timestamps %s (period %.2f ns)", g_ts_state > 0 ? "on" : "off", g.props.limits.timestampPeriod);
    }
    if (g_ts_state > 0) {
        vkCmdResetQueryPool(g_cb, g_ts_pool, 0, 2);
        vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_ts_pool, 0);
    }
    if (!g_occ_pool) {
        static int tried;
        if (!tried++) {
            // occlusion_queries=off (FF_OCCLUSION_QUERIES=0; restart): no pool, every report reads as visible (the game
            // then draws what its queries would have culled; characters behind its own occlusion tests stay visible)
            if (ff_cfg_on("occlusion_queries", 1)) {
                VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, OCC_QCAP, 0};
                if (vkCreateQueryPool(g.dev, &qi, NULL, &g_occ_pool) != VK_SUCCESS) g_occ_pool = VK_NULL_HANDLE;
                g_occ_dirty = OCC_QCAP;
            } else rt_log("vk: occlusion queries off (occlusion_queries): reports read as visible");
        }
    }
    if (g_occ_pool && g_occ_dirty) vkCmdResetQueryPool(g_cb, g_occ_pool, 0, g_occ_dirty), g_occ_dirty = 0;
}

static void barrier(void) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         NULL, 0, NULL);
}

static void cpu_effect(uint32_t op, const void *a);
static void end_rendering(void);
static void dpools_reset(void);
static void bviews_release(void);

// ---- hazards between the CPU work of a replay and the GPU work recorded before it
// GPU work runs when the recording is submitted, CPU work of the replay (buffer copies, fills, uniform updates, the
// snapshots staging takes) when it is replayed. Placed memory is shared, so the CPU work waits for the recorded GPU
// work (cb_sync) when it reads what that work writes, or writes what it reads or writes. Readbacks count as GPU
// writes of their guest range (they land at the sync).
typedef struct { uint64_t a, b; } Rng;
typedef struct { Rng *r; int n, cap; uint64_t lo, hi; } RngSet;
static RngSet g_hr, g_hw;   // ranges the recorded GPU work reads in placed memory / writes
enum { HZ_RAW, HZ_WAR, HZ_WAW, HZ_N };
// FF (replay speed): which 64 KiB pieces of guest memory a list of ranges touches (a bit each; addresses 4 GiB apart
// share one). Nearly every binding is of memory no recorded work writes, and nearly every write of memory nothing was
// staged from: these say so without a walk through the 150 written ranges (fwd_find, rs_hit) or the up to 4096 staged
// ones (sr_written).
typedef struct { uint64_t w[1024]; int any; } Pieces;
static Pieces g_hwp, g_srp;   // g_hw (all readbacks are in it), g_sr
static void pieces_add(Pieces *p, uint64_t a, uint64_t n) {
    p->any = 1;
    if (n >= 1ull << 32) { memset(p->w, 0xff, sizeof p->w); return; }
    for (uint64_t i = a >> 16, e = (a + n - 1) >> 16; i <= e; i++) p->w[i >> 6 & 1023] |= 1ull << (i & 63);
}
static int pieces_hit(const Pieces *p, uint64_t a, uint64_t n) {   // 0: [a, a+n) overlaps none of the ranges
    if (n >= 1ull << 32) return p->any;
    for (uint64_t i = a >> 16, e = (a + n - 1) >> 16; i <= e; i++) if (p->w[i >> 6 & 1023] >> (i & 63) & 1) return 1;
    return 0;
}
static void pieces_clear(Pieces *p) { if (p->any) memset(p, 0, sizeof *p); }
static uint64_t g_syncs[HZ_N], g_sync_ns;
// (g_in_op, declared above) inside a draw or dispatch: its staging, descriptor set and buffer views are in use
static int g_rb_mark; // readbacks before this one were registered before the current draw / dispatch

// ---- staging reuse (FF_GFX_STAGE_REUSE, default on): within one run of the command buffer, a read-only binding of
// the same guest range (UE's view / primitive uniform buffers, shared vertex buffers, program constants) is staged
// once and later bindings use that copy. A write to the range in the run (GPU work registering a readback, CPU work in
// the replay through cpu_dst) drops it; the table empties when the run ends (cb_run). The bytes are the snapshot at
// the first binding instead of at each one: the GPU of the Switch reads them at execution, later than either.
typedef struct { uint64_t a, n; VkBuffer b; uint64_t off; uint32_t isz, end; } SReuse;   // isz: an index range of that
                                                                                   // index size; end: 1 + its largest index, 0 not known
#define SR_CAP 4096
#define SR_HASH 8192
static SReuse g_sr[SR_CAP];
static uint16_t g_srh[SR_HASH];   // index + 1 into g_sr, 0 empty (open addressing)
static int g_nsr, g_sr_on = -1;
static uint64_t g_sr_lo = ~0ull, g_sr_hi;   // the span of the entries (a write outside it costs one compare)
static uint32_t sr_slot(uint64_t a, uint64_t n) {
    uint64_t h = (a ^ (n * 0x9E3779B97F4A7C15ull)) * 0xff51afd7ed558ccdull;
    return (uint32_t)(h >> 40) & (SR_HASH - 1);
}
static uint64_t g_sr_rev = 1;   // moves when entries leave the table (texel_view)
static void sr_clear(void) {
    if (!g_nsr) return;
    g_sr_rev++;
    memset(g_srh, 0, sizeof g_srh);
    pieces_clear(&g_srp);
    g_nsr = 0, g_sr_lo = ~0ull, g_sr_hi = 0;
}
static int sr_lookup(uint64_t a, uint64_t n, uint64_t align, VkBuffer *b, uint64_t *off, uint32_t isz, uint32_t *end) {
    if (g_sr_on <= 0 || !g_nsr) return 0;
    for (uint32_t i = sr_slot(a, n), k = 0; k < SR_HASH && g_srh[i]; i = (i + 1) & (SR_HASH - 1), k++) {
        const SReuse *e = &g_sr[g_srh[i] - 1];
        if (e->a == a && e->n == n && (!isz || e->isz == isz)) {
            if (isz) *end = e->end;
            if (align > 1 && (e->off & (align - 1))) continue;
            *b = e->b, *off = e->off;
            ff_perf.reused_bytes += n;
            return 1;
        }
    }
    return 0;
}
static int sr_find(uint64_t a, uint64_t n, uint64_t align, VkBuffer *b, uint64_t *off) {
    return sr_lookup(a, n, align, b, off, 0, NULL);
}
static void sr_add(uint64_t a, uint64_t n, VkBuffer b, uint64_t off) {
    if (g_sr_on < 0) {
        g_sr_on = ff_cfg_on("gfx_stage_reuse", 1);
        rt_log("vk: staging reuse within a run %s (FF_GFX_STAGE_REUSE)", g_sr_on ? "on" : "off");
    }
    if (!g_sr_on || g_nsr >= SR_CAP || !n) return;
    uint32_t i = sr_slot(a, n);
    while (g_srh[i]) i = (i + 1) & (SR_HASH - 1);
    g_sr[g_nsr] = (SReuse){a, n, b, off, 0, 0};
    g_srh[i] = (uint16_t)++g_nsr;
    pieces_add(&g_srp, a, n);
    if (a < g_sr_lo) g_sr_lo = a;
    if (a + n > g_sr_hi) g_sr_hi = a + n;
}
static SReuse *sr_index(uint64_t a, uint64_t n, uint32_t isz) {   // the entry of an index range, NULL: none
    if (g_nsr)
        for (uint32_t i = sr_slot(a, n); g_srh[i]; i = (i + 1) & (SR_HASH - 1)) {
            SReuse *e = &g_sr[g_srh[i] - 1];
            if (e->a == a && e->n == n && e->isz == isz) return e;
        }
    return NULL;
}
static void sr_written(uint64_t a, uint64_t n) {   // a write to [a, a+n): entries overlapping it go (n = 0 marks dead)
    if (!g_nsr || !n || a >= g_sr_hi || a + n <= g_sr_lo || !pieces_hit(&g_srp, a, n)) return;
    for (int i = 0; i < g_nsr; i++)
        if (g_sr[i].n && a < g_sr[i].a + g_sr[i].n && g_sr[i].a < a + n) g_sr[i].a = ~0ull, g_sr[i].n = 0, g_sr_rev++;
}

static void rs_add(RngSet *s, uint64_t a, uint64_t n) {
    if (!n) return;
    if (s == &g_hw) sr_written(a, n), pieces_add(&g_hwp, a, n);
    uint64_t b = a + n;
    if (!s->n) s->lo = a, s->hi = b;
    else {
        if (a < s->lo) s->lo = a;
        if (b > s->hi) s->hi = b;
        Rng *l = &s->r[s->n - 1];
        if (a <= l->b && b >= l->a) {   // touches the last one (draws keep reading the same buffers)
            if (a < l->a) l->a = a;
            if (b > l->b) l->b = b;
            return;
        }
        if (s->n >= 4096) {   // a long list: one range from here on (more waits, never fewer)
            s->r[0] = (Rng){s->lo, s->hi};
            s->n = 1;
            if (s == &g_hw) pieces_add(&g_hwp, s->lo, s->hi - s->lo);
            return;
        }
    }
    if (s->n == s->cap) s->r = realloc(s->r, sizeof *s->r * (size_t)(s->cap = s->cap ? s->cap * 2 : 256));
    s->r[s->n++] = (Rng){a, b};
}

static int rs_hit(const RngSet *s, uint64_t a, uint64_t n) {
    if (!s->n || !n || a >= s->hi || a + n <= s->lo || (s == &g_hw && !pieces_hit(&g_hwp, a, n))) return 0;
    for (int i = s->n - 1; i >= 0; i--)
        if (a < s->r[i].b && a + n > s->r[i].a) return 1;
    return 0;
}

// Image views dropped from a texture's view cache while a recording may still use them: destroyed after it ran
static VkImageView *g_dead_views;
static int g_ndead, g_capdead;
static void view_retire(VkImageView v) {
    if (!g_recording) {
        vkDestroyImageView(g.dev, v, NULL);
        return;
    }
    if (g_ndead == g_capdead) g_dead_views = realloc(g_dead_views, sizeof *g_dead_views * (size_t)(g_capdead = g_capdead ? g_capdead * 2 : 64));
    g_dead_views[g_ndead++] = v;
}

// Ends the recording, runs it and waits; then the readbacks and the deferred CPU side effects. Recording is off after.
static int g_in_run;   // cb_run's own end_rendering: no FF_GFX_PASS_DUMP readback from inside it
// FF: counts the runs: staging, descriptor sets and views of an earlier run may be gone (cb_flush resets the arenas,
// cb_run destroys retired views); the replay's memos of them (bank_stage, dset_bind) hold for one run.
static uint64_t g_arena_gen = 1;

// Only consider completed readbacks. A later dense copy covering the whole
// destination supersedes this transfer, including repeated forwarded writes.
// The search is bounded and never includes pending work from a split draw.
static int superseded_readback(const Readback *r, int left) {
    if (r->rows != 1 || r->conv || !r->row_bytes) return 0;
    uintptr_t a = (uintptr_t)r->dst;
    for (int j = 1; j < left && j <= 16; j++) {
        const Readback *later = r + j;
        if (later->rows != 1 || later->conv || later->row_bytes < r->row_bytes) continue;
        uintptr_t b = (uintptr_t)later->dst;
        if (a >= b && a - b <= later->row_bytes - r->row_bytes) return 1;
    }
    return 0;
}

// ---- early submission (gfx_early_submit, FF_GFX_EARLY_SUBMIT: microseconds of recording between two, default 1500,
// 0 off). A run used to reach the GPU only when it ended, so the GPU idled while the replay recorded and the replay
// then slept for all of the GPU's time (console, 01.17: 28 ms of replay, then 8 ms of waiting a frame). Now the
// finished passes go to the GPU while the replay records the next ones. Nothing else moves: the run still ends at the
// same places (a hazard, the submission's end) with a wait for all of it (the fence of the last submission covers
// every one before it in the queue), and only then are readbacks and counters written, events signalled, and the
// staging, descriptor sets and views it used given back. Kicks happen only between two records of the replay loop
// (kick_poll), outside a pass, a draw and an occlusion query, so no record is split. Barriers reach across command
// buffers of a queue; binding state does not (D.valid).
static void cb_kick(void) {
    if (g_ts_state > 0) vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts_pool, 2u * (uint32_t)g_kicked + 1);
    rc_submit(g_cb, VK_NULL_HANDLE);
    g_kicked++, g_kicks++, ff_perf.gpu_runs++;
    g_cb = g_cbs[g_kicked];
    rc_begin(g_cb);
    D.valid = 0;
    if (g_ts_state > 0) {
        vkCmdResetQueryPool(g_cb, g_ts_pool, 2u * (uint32_t)g_kicked, 2);
        vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_ts_pool, 2u * (uint32_t)g_kicked);
    }
    g_kick_ns = plat_now_ns();
}

// The replay loop, before a record and after a pass or dispatch ended: enough recorded for the GPU to start on it?
uint64_t plat_direct_free(void);   // (below: the largest free block of direct memory)
int plat_direct_low(void);         // (below: how often the guest found no memory)
static void kick_poll(void) {
    static int64_t every = -1;
    if (every < 0) {
        int us = ff_cfg_int("gfx_early_submit", 1500);
        every = us > 0 ? (int64_t)us * 1000 : 0;
        if (every) rt_log("vk: early submission: finished passes go to the GPU every %d us of recording (FF_GFX_EARLY_SUBMIT)", us);
        else rt_log("vk: early submission off (FF_GFX_EARLY_SUBMIT): a run goes to the GPU when it ends");
    }
    g_kick_ok = 0;
    if (!every || !g_recording || g_in_op || g_occ_open || dg_rec || g_kicked >= KICK_MAX) return;
    if (!g_cbs[g_kicked + 1] || plat_now_ns() - g_kick_ns < (uint64_t)every) return;
    static int used;   // command buffers past the first that have recorded before (their driver buffers exist)
    if (g_kicked + 1 > used) {   // a new one makes its upload buffer on its first draw: only while memory is left
        if (plat_direct_free() < (32ull << 20)) return;
        used = g_kicked + 1;
    }
    cb_kick();
}

static void cb_run(void) {
    g_arena_gen++;
    g_in_run = 1;
    end_rendering();
    g_in_run = 0;
    uint32_t ncb = (uint32_t)g_kicked + 1;   // (this one and those cb_kick submitted)
    if (g_ts_state > 0) vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts_pool, 2 * ncb - 1);
    rc_submit(g_cb, g_fence);   // (after the staging copies it reads)
    g_recording = 0;
    rc_drain();
    uint64_t t0 = plat_now_ns();
    VkResult r = vkWaitForFences(g.dev, 1, &g_fence, VK_TRUE, 30ull * 1000000000ull);
    uint64_t waited = plat_now_ns() - t0;
    g_wait_ns += waited, g_waits++;
    ff_perf.gpu_wait_ns += waited, ff_perf.gpu_runs++;
    if (r != VK_SUCCESS) rt_fatal("vk: the GPU did not finish a submission in 30 s (%d)", (int)r);
    if (g_ts_state > 0) {
        uint64_t ts[2 * (KICK_MAX + 1)], busy = 0, at = 0;
        if (vkGetQueryPoolResults(g.dev, g_ts_pool, 0, 2 * ncb, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            for (uint32_t i = 0; i < ncb; i++) {   // (one may start before the one before it has drained: no time twice)
                uint64_t from = i && ts[2 * i] < at ? at : ts[2 * i];
                if (ts[2 * i + 1] > from) busy += ts[2 * i + 1] - from, at = ts[2 * i + 1];
            }
        ff_perf.gpu_ns += (uint64_t)((double)busy * g.props.limits.timestampPeriod);
    }
    VKCHECK(vkResetFences(g.dev, 1, &g_fence));
    for (uint32_t i = 0; i < ncb; i++) VKCHECK(vkResetCommandBuffer(g_cbs[i], 0));
    g_kicked = 0, g_cb = g_cbs[0];
    // A wait inside a draw or dispatch (a hazard while it stages): the readbacks it registered itself are for GPU work
    // not recorded yet; they stay for the next run (with their ranges still pending).
    int nrb = g_in_op && g_rb_mark <= g_nrb ? g_rb_mark : g_nrb;
    for (int i = 0; i < nrb; i++) {
        Readback *b = &g_rb[i];
        if (superseded_readback(b, nrb - i)) {
            ff_perf.rb_saved += b->row_bytes;
            continue;
        }
        ff_perf.readback_bytes += b->rows * b->row_bytes;
        // (the workers copy these too; where two land on the same bytes, the later one still goes last)
        if (b->rows && cj_writes((uint64_t)(uintptr_t)b->dst, (b->rows - 1) * b->dst_pitch + b->row_bytes)) cj_wait();
        if (b->rows == 1 && b->conv != 1) {
            cj_copy(b->dst, b->src, b->row_bytes);
            continue;
        }
        for (uint64_t y = 0; y < b->rows; y++) {
            if (b->conv == 1) float_to_d24(b->dst + y * b->dst_pitch, b->src + y * b->src_pitch, b->row_bytes);
            else memcpy(b->dst + y * b->dst_pitch, b->src + y * b->src_pitch, b->row_bytes);
        }
    }
    cj_wait();
    memmove(g_rb, g_rb + nrb, sizeof *g_rb * (size_t)(g_nrb - nrb));
    g_nrb -= nrb;
    g_rb_mark = 0;
    sr_clear();   // (guest memory has the readbacks now; the staging may be reset)
    for (int i = 0; i < g_ndead; i++) vkDestroyImageView(g.dev, g_dead_views[i], NULL);
    g_ndead = 0;
    imem_release_pending();   // (ranges of images destroyed while this was recorded)
    occ_resolve();   // (counter values before the events the game waits on)
    for (int i = 0; i < g_ndef; i++) cpu_effect(g_def[i].op, g_def[i].a);
    g_ndef = 0;
    g_hr.n = g_hw.n = 0;
    pieces_clear(&g_hwp);
    for (int i = 0; i < g_nrb; i++)   // (kept readbacks of the current draw / dispatch)
        rs_add(&g_hw, (uint64_t)(uintptr_t)g_rb[i].dst, g_rb[i].rows ? (g_rb[i].rows - 1) * g_rb[i].dst_pitch + g_rb[i].row_bytes : 0);
}

// cb_run and the arena resets (staging, descriptor sets, buffer views)
static void cb_flush(void) {
    if (!g_recording) { cj_wait(); return; }   // (no queued copy outlives its submission)
    cb_run();
    dpools_reset();
    bviews_release();
    stage_reset();
}

// A hazard: the recorded work runs now and recording goes on (inside a draw the arenas it uses stay).
static void cb_sync(int why) {
    if (!g_recording) return;
    uint64_t t0 = plat_now_ns();
    g_syncs[why]++;
    ff_perf.hazard_syncs++;
    if (g_in_op) cb_run();
    else cb_flush();
    cb_begin();
    g_sync_ns += plat_now_ns() - t0;
}

// read-after-write waits by the source line of the reader (the hazard summary in gs_stats_log)
static struct { int line; uint64_t n; } g_hz_at[16];
static int g_hz_line;
static void hz_cpu_read(uint64_t a, uint64_t n) {
    if (rs_hit(&g_hw, a, n)) {
        for (int i = 0; i < 16; i++)
            if (g_hz_at[i].line == g_hz_line || !g_hz_at[i].line) { g_hz_at[i].line = g_hz_line, g_hz_at[i].n++; break; }
        cb_sync(HZ_RAW);
    }
}
static void hz_cpu_write(uint64_t a, uint64_t n) {
    if (rs_hit(&g_hw, a, n)) cb_sync(HZ_WAW);
    else if (rs_hit(&g_hr, a, n)) cb_sync(HZ_WAR);
}

static void readback_add(Readback b) {
    if (g_nrb == g_caprb) g_rb = realloc(g_rb, sizeof *g_rb * (size_t)(g_caprb = g_caprb ? g_caprb * 2 : 64));
    g_rb[g_nrb++] = b;
}

// A readback into guest memory: the CPU must not see or overwrite that range before it lands
static void readback_guest(Readback b) {
    rs_add(&g_hw, (uint64_t)(uintptr_t)b.dst, b.rows ? (b.rows - 1) * b.dst_pitch + b.row_bytes : 0);
    // rs_add(&g_hw, ...) already invalidated the staging reuse table.
    readback_add(b);
}

// ---- storage a compute dispatch that did not run was bound to (its outputs are undefined)
// A dispatch is skipped when its program has no translation (the PS4 runs no translator: a shader missing from the
// pack), no pipeline, or a resource it reads is missing. Its storage outputs then keep whatever the memory held, which
// for UE's transient buffers is recycled memory. UE reads GPU results back through a buffer copy, and some of its
// readers trust them: DistanceFieldStreaming's ComputeDistanceFieldAssetWantedMipsCS resets the streaming request
// counter, and with it skipped the CPU took 4095 "requests" out of stale ASCII and corrupted its asset states (the
// first PS4 live run's crash at main+0x164d8f8, 2026-12-19). The storage buffers bound for a skipped dispatch since
// the dispatch before it are recorded for the submission, and a buffer copy out of them gives zeros, as a GPU feedback
// buffer with nothing in it (counters 0). GPU work that writes a range afterwards (a dispatch or draw that runs, a
// clear, a copy into it, a uniform update) takes it off the list. Nothing changes while every dispatch runs.
static Rng g_skip[256];          // this submission's ranges
static int g_nskip;
static uint16_t g_cs_fresh;      // compute storage slots bound since the last dispatch
static uint64_t g_skip_copies, g_skip_bytes;

static void skip_clear(uint64_t a, uint64_t n) {   // [a, a+n) written: entries it touches leave the list
    if (!g_nskip || !n) return;
    uint64_t b = a + n;
    for (int i = 0; i < g_nskip;)
        if (g_skip[i].a < b && a < g_skip[i].b) g_skip[i] = g_skip[--g_nskip];
        else i++;
}

static void skip_add(uint64_t a, uint64_t n) {
    if (!a || !n) return;
    for (int i = 0; i < g_nskip; i++)
        if (g_skip[i].a == a && g_skip[i].b == a + n) return;
    if (g_nskip < (int)(sizeof g_skip / sizeof g_skip[0])) g_skip[g_nskip++] = (Rng){a, a + n};   // (full: not recorded)
}

static int skip_hit(uint64_t a, uint64_t n) {
    for (int i = 0; i < g_nskip; i++)
        if (g_skip[i].a < a + n && a < g_skip[i].b) return 1;
    return 0;
}

// After a copy of [src, src+n) to dst: the bytes that came from skipped storage become zeros.
static void skip_zero_copy(uint64_t src, uint8_t *dst, uint64_t n) {
    for (int i = 0; i < g_nskip; i++) {
        uint64_t lo = g_skip[i].a > src ? g_skip[i].a : src, hi = g_skip[i].b < src + n ? g_skip[i].b : src + n;
        if (lo >= hi) continue;
        memset(dst + (lo - src), 0, hi - lo);
        g_skip_bytes += hi - lo;
    }
    if (!g_skip_copies++)
        rt_log("vk: a buffer copy reads storage a skipped compute dispatch was bound to (%#llx, %llu bytes): those bytes "
               "copy as zeros (undefined GPU output; see skip_add)", (unsigned long long)src, (unsigned long long)n);
}

// ---------------------------------------------------------------- guest memory the GPU reads
// A host pointer for [addr, addr+size) of pool storage the CPU can read, NULL for the GPU address window (physical and
// virtual pools, no host storage) or unmapped memory.
static const uint8_t *guest_src(uint64_t addr, uint64_t size) {
    if (!addr || nvn_gpu_only(addr)) return NULL;
    if (!mem_guest_readable(addr, size ? size : 1)) return NULL;
    if (dg_rec) dg_mem_read(addr, size);   // diag: a frame capture records what the GPU side reads
    return (const uint8_t *)(uintptr_t)addr;
}

// guest_src for bytes the CPU reads / writes now, after the recorded GPU work they depend on
static const uint8_t *cpu_src_(uint64_t addr, uint64_t size, int line) {
    const uint8_t *p = guest_src(addr, size);
    g_hz_line = line;
    if (p) hz_cpu_read(addr, size);
    return p;
}
#define cpu_src(a, n) cpu_src_(a, n, __LINE__)
static uint8_t *cpu_dst(uint64_t addr, uint64_t size) {
    const uint8_t *p = guest_src(addr, size);
    if (p) {
        hz_cpu_write(addr, size), sr_written(addr, size);
        if (cj_reads(addr, size)) cj_wait();   // (draws before this write were staged from the bytes there now)
    }
    return (uint8_t *)(uintptr_t)p;
}

// ---- placed pools: pool storage that is Vulkan memory mapped at the pool's own address (see the top of the file)
typedef struct { uint64_t a, n; VkDeviceMemory mem; VkBuffer buf; uint64_t pool; } Placed;
static Placed *g_pl;   // sorted by address, disjoint
static int g_npl, g_cappl;
static uint64_t g_pl_bytes, g_pl_peak, g_pl_made, g_pl_refused, g_pl_direct, g_pl_staged;

static int placed_find(uint64_t a) {   // the last entry starting at or below a, -1 none
    int lo = 0, hi = g_npl;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (g_pl[m].a <= a) lo = m + 1;
        else hi = m;
    }
    return lo - 1;
}

// The placed buffer holding [addr, addr+n) (n > 0) and the offset of addr in it; 0 when it is not placed memory
static int placed_buf(uint64_t addr, uint64_t n, VkBuffer *buf, uint64_t *off) {
    if (!g_npl || !addr || !n) return 0;
    int i = placed_find(addr);
    if (i < 0 || addr - g_pl[i].a >= g_pl[i].n || n > g_pl[i].n - (addr - g_pl[i].a)) return 0;
    *buf = g_pl[i].buf;
    *off = addr - g_pl[i].a;
    return 1;
}

// bytes from addr to the end of its placed range, 0 when not placed
static uint64_t placed_left(uint64_t addr) {
    int i = g_npl ? placed_find(addr) : -1;
    return i >= 0 && addr - g_pl[i].a < g_pl[i].n ? g_pl[i].n - (addr - g_pl[i].a) : 0;
}

// ---- forwarding (FF_GFX_FORWARD, default on with the lazy write flush): a buffer the recorded GPU work writes in
// the copying path lives in staging until its readback at the end of the run. A later binding that reads (or
// writes) a range inside it binds that staging directly instead of waiting for the run and staging the guest bytes
// again, as the GPU would see its own write on the Switch. The newest readback overlapping the range decides; a range
// that straddles a readback's edge, a strided or converted readback, or placed memory waits as before (cb_sync).
static int g_forward = -1;
static int fwd_find(uint64_t addr, uint64_t size, uint64_t align, VkBuffer *buf, uint64_t *off, uint8_t **p) {
    if (g_forward <= 0 || !addr || !size || !g_nrb || !g_hw.n ||
        addr >= g_hw.hi || addr + size <= g_hw.lo || !pieces_hit(&g_hwp, addr, size) || placed_left(addr)) return 0;
    for (int i = g_nrb - 1; i >= 0; i--) {
        const Readback *r = &g_rb[i];
        uint64_t ra = (uint64_t)(uintptr_t)r->dst, rn = r->rows ? (r->rows - 1) * r->dst_pitch + r->row_bytes : 0;
        if (addr >= ra + rn || addr + size <= ra) continue;
        int linear = !r->conv && (r->rows == 1 || (r->dst_pitch == r->row_bytes && r->src_pitch == r->row_bytes));
        if (!linear || addr < ra || addr + size > ra + rn) return 0;
        const uint8_t *q = r->src + (addr - ra);
        for (int c = 0; c < g_nchunks; c++) {
            const Chunk *k = &g_chunks[c];
            if (q < k->map || q + size > k->map + k->size) continue;
            uint64_t o = (uint64_t)(q - k->map);
            if (align > 1 && o % align) return 0;
            *buf = k->buf, *off = o, *p = (uint8_t *)(uintptr_t)q;
            ff_perf.forwards++;
            return 1;
        }
        return 0;
    }
    return 0;
}

// A clear of a range that lies inside storage a shader of this run wrote: into that staging, in GPU order, so its
// readback carries the clear to guest memory (the CPU form waited for the run first: UE clears the start of a buffer
// it is about to write again once a frame, right behind the base pass, the longest wait of the frame). 1 when recorded.
static int fwd_fill(uint64_t dst, uint64_t n, uint32_t value) {
    VkBuffer b;
    uint64_t off;
    uint8_t *p;
    static int on = -1;
    if (on < 0) on = !env_off("FF_GFX_FWD_FILL");
    if (!on || !n || g_in_op || !fwd_find(dst, n, 4, &b, &off, &p)) return 0;
    end_rendering();
    barrier();
    vkCmdFillBuffer(g_cb, b, off, n, value);
    barrier();
    sr_written(dst, n);
    g_fwd_fills++;
    return 1;
}

// ---------------------------------------------------------------- textures
// Images share blocks of device memory: each allocation of its own costs 64 KiB the PS4 driver puts after it, stays up
// to 96 MiB in its quarantine when freed, and leaves a hole between the guest's pages. Images of 8 MiB and more keep
// their own. A block's free ranges are sorted and joined; the best fit is taken.
#define IBLK_SIZE (32ull << 20)
#define IBLK_LARGE (8ull << 20)
typedef struct { uint64_t off, size; } IRange;
typedef struct { VkDeviceMemory mem; uint64_t size, used; uint32_t type; IRange *fr; int nfr, cap; } IBlock;
static IBlock g_ib[512];
static int g_nib;
static uint64_t g_ib_bytes, g_ib_used;
typedef struct { int blk; uint64_t off, size; } IPend;
static IPend *g_ipend;
static int g_nipend, g_cipend;

static void iblock_free(IBlock *b) {
    dev_free(b->mem, b->size);
    g_ib_bytes -= b->size;
    free(b->fr);
    *b = (IBlock){0};
}
static void imem_put(int k, uint64_t off, uint64_t size) {
    IBlock *b = &g_ib[k];
    int i = 0;
    while (i < b->nfr && b->fr[i].off < off) i++;
    int prev = i > 0 && b->fr[i - 1].off + b->fr[i - 1].size == off, next = i < b->nfr && off + size == b->fr[i].off;
    if (prev && next) {
        b->fr[i - 1].size += size + b->fr[i].size;
        memmove(&b->fr[i], &b->fr[i + 1], sizeof *b->fr * (size_t)(--b->nfr - i));
    } else if (prev) b->fr[i - 1].size += size;
    else if (next) b->fr[i].off = off, b->fr[i].size += size;
    else {
        if (b->nfr == b->cap) b->fr = realloc(b->fr, sizeof *b->fr * (size_t)(b->cap = b->cap ? b->cap * 2 : 16));
        memmove(&b->fr[i + 1], &b->fr[i], sizeof *b->fr * (size_t)(b->nfr++ - i));
        b->fr[i] = (IRange){off, size};
    }
}
static void imem_release(int k, uint64_t off, uint64_t size) {
    imem_put(k, off, size);
    g_ib[k].used -= size, g_ib_used -= size;
}
static void imem_trim_empty(int keep) {   // empty blocks go back to the system, but for `keep` of them
    for (int i = 0; i < g_nib; i++)
        if (g_ib[i].mem && !g_ib[i].used && keep-- <= 0) iblock_free(&g_ib[i]);
}
static void imem_release_pending(void) {
    for (int i = 0; i < g_nipend; i++) imem_release(g_ipend[i].blk, g_ipend[i].off, g_ipend[i].size);
    if (g_nipend) imem_trim_empty(1);
    g_nipend = 0;
}
static void imem_free(VkDeviceMemory mem, int blk, uint64_t off, uint64_t size) {
    if (blk < 0) dev_free(mem, size);
    else if (!g_recording) imem_release(blk, off, size);
    else {   // the recording may use it: free once that has run
        if (g_nipend == g_cipend) g_ipend = realloc(g_ipend, sizeof *g_ipend * (size_t)(g_cipend = g_cipend ? g_cipend * 2 : 64));
        g_ipend[g_nipend++] = (IPend){blk, off, size};
    }
}
static int imem_take(uint64_t size, uint64_t align, uint32_t type, VkDeviceMemory *mem, int *blk, uint64_t *off) {
    int bk = -1, br = 0;
    uint64_t best = ~0ull, bat = 0;
    for (int k = 0; k < g_nib; k++) {
        IBlock *b = &g_ib[k];
        if (!b->mem || b->type != type || b->size - b->used < size) continue;
        for (int i = 0; i < b->nfr; i++) {
            uint64_t at = (b->fr[i].off + align - 1) & ~(align - 1), gap = at - b->fr[i].off;
            if (b->fr[i].size >= gap + size && b->fr[i].size < best) best = b->fr[i].size, bk = k, br = i, bat = at;
        }
    }
    if (bk < 0) return 0;
    IBlock *b = &g_ib[bk];
    IRange f = b->fr[br];
    memmove(&b->fr[br], &b->fr[br + 1], sizeof *b->fr * (size_t)(--b->nfr - br));
    if (bat > f.off) imem_put(bk, f.off, bat - f.off);
    if (f.off + f.size > bat + size) imem_put(bk, bat + size, f.off + f.size - bat - size);
    b->used += size, g_ib_used += size;
    *mem = b->mem, *blk = bk, *off = bat;
    return 1;
}
static VkResult imem_alloc(uint64_t size, uint64_t align, uint32_t type, VkDeviceMemory *mem, int *blk, uint64_t *off) {
    static int pool = -1;
    if (pool < 0) pool = !env_off("FF_GFX_IMAGE_BLOCKS");
    *blk = -1, *off = 0;
    if (!pool || size >= IBLK_LARGE) return dev_alloc(size, type, mem);
    if (imem_take(size, align, type, mem, blk, off)) return VK_SUCCESS;
    int k = 0;
    while (k < g_nib && g_ib[k].mem) k++;
    if (k < (int)(sizeof g_ib / sizeof *g_ib))
        for (uint64_t bs = IBLK_SIZE; bs >= IBLK_LARGE; bs /= 2) {
            VkDeviceMemory m;
            if (dev_alloc(bs, type, &m) != VK_SUCCESS) continue;
            g_ib[k] = (IBlock){m, bs, 0, type, NULL, 0, 0};
            if (k == g_nib) g_nib++;
            g_ib_bytes += bs;
            imem_put(k, 0, bs);
            return imem_take(size, align, type, mem, blk, off) ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    return dev_alloc(size, type, mem);   // (no block fits: the image alone may)
}

typedef struct { uint8_t level, kind; uint16_t layer, nlayers; VkImageView v; } View;
typedef struct VTex {
    uint64_t addr;
    int fmt, target, samples;
    uint32_t w, h, d, levels;   // the key: storage address and the description
    VkImage img;
    VkDeviceMemory mem;
    uint64_t bytes;   // of mem (vk_mem_text's live totals)
    int blk;          // its block of image memory (-1: mem is its own)
    uint64_t moff;    // and the offset there
    uint64_t span;    // bytes of guest storage from addr
    uint64_t write_at;   // st.presents + 1 when the GPU last wrote it (tex_evict: storage another image took over)
    uint64_t last_use;   // st.presents when a draw, copy or view last reached it (tex_trim)
    uint32_t rt_run;     // presents in a row (gaps of one allowed) that rendered into it, up to rt_at
    uint64_t rt_at;      // st.presents + 1 of the last one (rt_seen)
    uint32_t fails;      // tries to make its image that found no memory (tex_get waits longer after each)
    uint64_t retry_at;   // st.presents of the next one
    uint64_t need;       // the bytes the last one asked for
    uint64_t asked_at;   // st.presents when tex_retry last asked what is free
    uint8_t from_guest, gpu_written, by_shader, by_copy, by_rt;   // by_copy: a buffer-to-texture copy filled it; by_rt: rendered to   // its contents came from the guest's storage / the GPU wrote it since (tex_trim)
    uint64_t failed_at;   // st.presents + 1 when its image or memory could not be made (tex_get tries again later)
    TexVkFormat tf;
    VkImageType type;
    VkImageAspectFlags aspect;
    uint32_t layers, depth3d;
    uint8_t color_rt, ds_rt, blit_src, blit_dst, is_int, compressed, storage, cube;
    uint32_t img_levels;   // levels of the Vulkan image (the description's count clamped to the size)
    View views[16];
    int nviews;
    nvn_texdesc desc;
    struct SView { uint32_t k[4]; VkImageView v; } *sv;   // shader views (sampled / storage), kept with the image
    int nsv, capsv;
} VTex;

static VTex **g_tex;   // open addressing on the key hash
static uint32_t g_tex_cap, g_tex_n;

static uint64_t tex_hash(uint64_t addr, const nvn_texdesc *d) {
    uint64_t h = addr * 0x9E3779B97F4A7C15ull;
    h ^= ((uint64_t)d->format << 48) ^ ((uint64_t)d->target << 40) ^ ((uint64_t)d->width << 20) ^ d->height;
    h ^= ((uint64_t)d->depth << 32) ^ ((uint64_t)d->levels << 56) ^ ((uint64_t)d->samples << 60);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 31);
}
static int tex_same(const VTex *v, uint64_t addr, const nvn_texdesc *d) {
    return v->addr == addr && v->fmt == d->format && v->target == d->target && v->w == d->width && v->h == d->height &&
           v->d == d->depth && v->levels == d->levels && v->samples == d->samples;
}
static VTex **tex_slot(uint64_t addr, const nvn_texdesc *d) {
    if (!g_tex_cap) {
        g_tex_cap = 4096;
        g_tex = calloc(g_tex_cap, sizeof *g_tex);
    }
    for (uint64_t i = tex_hash(addr, d) & (g_tex_cap - 1);; i = (i + 1) & (g_tex_cap - 1))
        if (!g_tex[i] || tex_same(g_tex[i], addr, d)) return &g_tex[i];
}
static void tex_rehash(void) {
    VTex **old = g_tex;
    uint32_t oc = g_tex_cap;
    g_tex_cap *= 2;
    g_tex = calloc(g_tex_cap, sizeof *g_tex);
    for (uint32_t i = 0; i < oc; i++)
        if (old[i]) *tex_slot(old[i]->addr, &old[i]->desc) = old[i];
    free(old);
}

static int is_int_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32: case VK_FORMAT_S8_UINT:
        return 1;
    default: return 0;
    }
}

static void tex_upload_storage(VTex *v);
static int trace_on(void);

// Registered view handles survive arena resets, but never an image destruction.
static uint64_t view_epoch = 1;
static void tex_destroy(VTex *v) {
    view_epoch++;
    if (v->mem) g_img_live--, g_img_live_bytes -= v->bytes, g_img_freed++;
    for (int i = 0; i < v->nviews; i++) vkDestroyImageView(g.dev, v->views[i].v, NULL);
    for (int i = 0; i < v->nsv; i++) vkDestroyImageView(g.dev, v->sv[i].v, NULL);
    free(v->sv);
    if (v->img) vkDestroyImage(g.dev, v->img, NULL);
    if (v->mem) imem_free(v->mem, v->blk, v->moff, v->bytes);
    free(v);
}

static void tex_remove(VTex **s);
uint64_t plat_direct_free(void);   // the largest free block of direct memory (all ones on Linux)

// Whether an image that found no memory is worth another try: 30 presents after the first failure, up to 120 after
// later ones, sooner when a free block could hold it. (What is free is asked only to come earlier: memory that waits in
// the driver's quarantine is not in it, and only an allocation that fails gives that back.)
static int tex_retry(VTex *v) {
    if (st.presents >= v->retry_at) return 1;
    if (st.presents < v->failed_at + 30 || (st.presents - v->failed_at) % 30 || v->asked_at == st.presents) return 0;
    v->asked_at = st.presents;
    return v->need && plat_direct_free() >= v->need + (1ull << 20);
}

// The image of a texture, made on first use. NULL when the format has no Vulkan mapping or the image cannot be made.
// FF: an image that could not be made for want of memory is tried again 30 presents later (tex_trim frees memory).
static VTex *tex_get(const tex_t *t) {
    if (!t) return NULL;
    uint64_t addr = (uintptr_t)t->mem;
    VTex **s = tex_slot(addr, &t->d);
    if (*s && dg_rec) dg_tex_touch(*s, 0);   // diag: images a frame capture needs
    uint32_t fails = 0;
    if (*s && !(*s)->img && (*s)->failed_at && !dg_rec && !g_in_run && tex_retry(*s)) {
        fails = (*s)->fails;
        tex_remove(s);
        s = tex_slot(addr, &t->d);
    }
    if (*s) {
        (*s)->last_use = st.presents;
        return (*s)->img ? *s : NULL;
    }
    // A new image records its clear or upload and a layout change: never inside a render pass (FF: since tex_trim
    // frees images, copies and clears reach this with a pass open, as draws' views always could).
    end_rendering();   // (does nothing outside a pass)
    VTex *v = calloc(1, sizeof *v);
    v->addr = addr;
    v->last_use = st.presents;   // (mem_recover below must not take it)
    v->desc = t->d;
    v->fmt = t->d.format;
    v->target = t->d.target;
    v->w = t->d.width;
    v->h = t->d.height;
    v->d = t->d.depth;
    v->levels = t->d.levels;
    v->samples = t->d.samples;
    v->fails = fails;
    *s = v;
    if (++g_tex_n * 2 > g_tex_cap) tex_rehash();
    if (!tex_vk_format(t->d.format, &v->tf)) {
        rt_log("vk: texture format %#x has no Vulkan mapping (%s): its uses are skipped", t->d.format,
               v->tf.reason ? v->tf.reason : "?");
        return NULL;
    }
    if (v->tf.astc_bw) LOG_ONCE("vk: ASTC textures are not decoded yet (first: format %#x): they read as zero", t->d.format);
    if (v->tf.expand_rgb) LOG_ONCE("vk: 3-component textures are not expanded yet (first: format %#x)", t->d.format);
    VkFormatProperties fp = vk_format_props(v->tf.vk);
    VkFormatFeatureFlags ff = fp.optimalTilingFeatures;
    uint32_t w = v->w ? v->w : 1, h = v->h ? v->h : 1, d = v->d ? v->d : 1;
    v->type = VK_IMAGE_TYPE_2D;
    v->layers = 1;
    v->depth3d = 1;
    switch (v->target) {
    case NVN_TEXTURE_TARGET_1D: v->type = VK_IMAGE_TYPE_1D; h = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: v->type = VK_IMAGE_TYPE_1D; v->layers = h; h = 1; break;
    case NVN_TEXTURE_TARGET_3D: v->type = VK_IMAGE_TYPE_3D; v->depth3d = d; break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY:
        v->layers = d; break;
    case NVN_TEXTURE_TARGET_CUBEMAP: v->layers = 6; break;
    case NVN_TEXTURE_TARGET_BUFFER: rt_log("vk: buffer textures are not images: skipped"); return NULL;
    default: break;
    }
    v->aspect = v->tf.depth || v->tf.stencil ? (v->tf.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                                   (v->tf.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)
                                             : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageUsageFlags use = 0;
    if (ff & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) use |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (ff & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) use |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) use |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (v->type != VK_IMAGE_TYPE_3D || 1) {
        if ((ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !(v->tf.depth || v->tf.stencil))
            use |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, v->color_rt = 1;
        if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) use |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, v->ds_rt = 1;
    }
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && v->samples <= 1) use |= VK_IMAGE_USAGE_STORAGE_BIT, v->storage = 1;
    v->blit_src = (ff & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;
    v->blit_dst = (ff & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
    v->is_int = (uint8_t)is_int_format(v->tf.vk);
    int bw = 1, bh = 1;
    nvn_fmt_bpb(v->fmt, &bw, &bh);
    v->compressed = bw > 1 || bh > 1;
    if (!use) {
        rt_log("vk: format %#x (Vulkan %d) has no usable features on this device: skipped", v->fmt, (int)v->tf.vk);
        return NULL;
    }
    uint32_t maxlv = 1;
    for (uint32_t m = w > h ? w : h; m > 1; m >>= 1) maxlv++;
    uint32_t levels = v->levels ? v->levels : 1;
    if (levels > maxlv) levels = maxlv;
    v->levels = levels;   // the key keeps the description's count (tex_same reads v->levels: restore below)
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = (v->target == NVN_TEXTURE_TARGET_CUBEMAP || v->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) && w == h &&
                        v->layers % 6 == 0 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    v->cube = ici.flags != 0;
    if (v->type == VK_IMAGE_TYPE_3D && v->color_rt) ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    v->img_levels = levels;
    ici.imageType = v->type;
    ici.format = v->tf.vk;
    ici.extent = (VkExtent3D){w, h, v->depth3d};
    ici.mipLevels = levels;
    ici.arrayLayers = v->layers ? v->layers : 1;
    ici.samples = v->samples > 1 ? (VkSampleCountFlagBits)v->samples : VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = use;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    v->levels = t->d.levels;
    if (vkCreateImage(g.dev, &ici, NULL, &v->img) != VK_SUCCESS) {
        rt_log("vk: cannot create a %ux%ux%u image of format %#x (%u levels, %u layers)", w, h, v->depth3d, v->fmt,
               levels, ici.arrayLayers);
        v->img = VK_NULL_HANDLE;
        v->failed_at = st.presents + 1, v->retry_at = st.presents + 30;
        return NULL;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, v->img, &mr);
    int mt = pick_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) mt = pick_memory(mr.memoryTypeBits, 0);
    VkResult ar = imem_alloc(mr.size, mr.alignment, (uint32_t)mt, &v->mem, &v->blk, &v->moff);
    static uint64_t recover_at;   // (a recovery waits for the GPU: at most one per present for images)
    if (ar != VK_SUCCESS && recover_at != st.presents + 1) {
        recover_at = st.presents + 1;
        mem_recover(mr.size, 0);
        ar = imem_alloc(mr.size, mr.alignment, (uint32_t)mt, &v->mem, &v->blk, &v->moff);
    }
    if (ar != VK_SUCCESS) {
        g_img_fail++;
        v->need = mr.size;
        v->retry_at = st.presents + (30u << (v->fails > 2 ? 2 : v->fails)), v->fails++;
        if (g_img_fail <= 20 || !(g_img_fail & (g_img_fail - 1)))   // (each line is a file write on this thread)
            rt_log("vk: out of device memory for a %ux%u image (%llu bytes); images live %llu (%.1f MiB), staging %.1f MiB "
                   "(%llu so far)", w, h, (unsigned long long)mr.size, (unsigned long long)g_img_live,
                   g_img_live_bytes / 1048576.0, stage_reserved / 1048576.0, (unsigned long long)g_img_fail);
        vkDestroyImage(g.dev, v->img, NULL);
        v->img = VK_NULL_HANDLE;
        v->failed_at = st.presents + 1;
        return NULL;
    }
    VKCHECK(vkBindImageMemory(g.dev, v->img, v->mem, v->moff));
    nvn_texlayout tl;
    nvn_tex_layout(&v->desc, &tl);
    v->span = tl.size;
    st.images++;
    st.image_bytes += mr.size;
    v->bytes = mr.size;
    v->last_use = st.presents;
    g_img_live++, g_img_live_bytes += mr.size;
    if ((rt_trace & RT_TRACE_GFX) || trace_on())
        rt_log("vk: image %#llx %ux%ux%u fmt %#x target %d levels %u layers %u samples %d%s%s",
               (unsigned long long)addr, w, h, v->depth3d, v->fmt, v->target, levels, ici.arrayLayers, v->samples,
               v->color_rt ? " colour-target" : "", v->ds_rt ? " depth-target" : "");
    // into GENERAL for good, with the storage's contents
    cb_begin();
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0,
                               VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, v->img,
                               {v->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &ib);
    tex_upload_storage(v);
    if (dg_rec) dg_tex_touch(v, 1);   // diag
    return v;
}

static uint32_t mip(uint32_t x, uint32_t l) { x >>= l; return x ? x : 1; }

// The storage's contents into the new image, level by level and layer by layer (block-linear deswizzled on the CPU).
// Storage in the GPU window, multisampled textures and ASTC are left as cleared to zero.
__attribute__((weak)) int plat_range_zero(uint64_t a, uint64_t n) { (void)a, (void)n; return 0; }
static uint64_t g_zero_images, g_zero_bytes;
static int g_tex_for_write;   // the image is being made for a shader to write (reg_view_uncached)

// Storage that is all zero, mostly because it was never touched: the image gets zeros without a read of the untouched
// pages, which would back them with direct memory for good. UE fills most textures by GPU copies, which only write the image here, so ~320 MiB of
// the guest's memory held nothing but zeros after a minute of play (Linux, 2026-12-23).
static int tex_upload_zeros(VTex *v, uint64_t size) {
    static int on = -1;
    if (on < 0) on = !env_off("FF_GFX_ZERO_SKIP");
    if (!on || (v->tf.depth && v->tf.stencil) || !plat_range_zero(v->addr, size)) return 0;
    g_zero_images++, g_zero_bytes += size;
    barrier();
    VkImageSubresourceRange r = {v->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (v->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearDepthStencilValue dv = {0.0f, 0};
        vkCmdClearDepthStencilImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &r);
    } else if (!v->compressed) {
        VkClearColorValue cv = {{0}};
        vkCmdClearColorImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
    } else {   // block-compressed images cannot be cleared: every level from the same zeros
        int bw, bh, bpb = nvn_fmt_bpb(v->fmt, &bw, &bh);
        uint64_t pitch = (uint64_t)((v->w + bw - 1) / bw) * (uint64_t)bpb, off;
        uint32_t rows = (v->h + bh - 1) / bh, band = pitch < (1u << 20) ? (uint32_t)((1u << 20) / pitch) : 1;
        if (band > rows) band = rows;
        VkBuffer buf;
        uint8_t *p = stage_upload(pitch * band, &buf, &off);
        if (!p) return 0;
        memset(p, 0, pitch * band);
        for (uint32_t l = 0; l < v->img_levels; l++) {
            uint32_t w = mip(v->w, l), h = mip(v->h, l), step = band * (uint32_t)bh;
            for (uint32_t y = 0; y < (v->layers ? v->layers : 1); y++)
                for (uint32_t z = 0; z < mip(v->depth3d, l); z++)
                    for (uint32_t at = 0; at < h; at += step) {
                        VkBufferImageCopy bic = {off, 0, 0, {v->aspect, l, y, 1}, {0, (int32_t)at, (int32_t)z},
                                                 {w, h - at < step ? h - at : step, 1}};
                        vkCmdCopyBufferToImage(g_cb, buf, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
                    }
        }
    }
    barrier();
    v->from_guest = 1;
    return 1;
}

static void tex_upload_storage(VTex *v) {
    if (v->tf.astc_bw && dg_astc_upload(v)) return;   // diag: ASTC without the GPU's decode, decoded on the CPU
    int bw, bh, bpb = nvn_fmt_bpb(v->fmt, &bw, &bh);
    int upload = bpb && v->samples <= 1 && !v->tf.astc_bw && !v->tf.expand_rgb && !nvn_gpu_only(v->addr);
    const char *e = plat_getenv("FF_GFX_UPLOAD");
    if (e && !strcmp(e, "0")) upload = 0;
    nvn_texlayout L;
    nvn_tex_layout(&v->desc, &L);
    if (upload && !cpu_src(v->addr, L.size)) upload = 0;
    if (upload && tex_upload_zeros(v, L.size)) return;
    // A large volume whose first use is a shader writing it (UE's distance field atlas, made anew at 32, 64 and 128 MiB
    // as it grows): its storage holds what was there before. Reading it backs all of it and takes seconds.
    if (upload && g_tex_for_write && v->type == VK_IMAGE_TYPE_3D && L.size >= (16ull << 20) && !v->compressed &&
        v->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        rt_log("vk: a %ux%ux%u volume (format %#x, %.0f MiB) made for a shader to write starts cleared", v->w, v->h, v->depth3d,
               v->fmt, L.size / 1048576.0);
        upload = 0;
    }
    if (!upload) {
        barrier();
        if (v->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !v->compressed) {
            VkClearColorValue cv = {{0}};
            VkImageSubresourceRange r = {v->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
        } else if (v->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            VkClearDepthStencilValue dv = {1.0f, 0};
            VkImageSubresourceRange r = {v->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearDepthStencilImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &r);
        }
        barrier();
        return;
    }
    if (v->aspect != VK_IMAGE_ASPECT_COLOR_BIT && v->tf.depth && v->tf.stencil) {
        barrier();   // packed depth-stencil storage differs from Vulkan's per-aspect copies: start cleared
        VkClearDepthStencilValue dv = {1.0f, 0};
        VkImageSubresourceRange r = {v->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &r);
        barrier();
        return;
    }
    barrier();
    uint32_t levels = v->levels ? v->levels : 1;
    uint32_t maxlv = 1;
    for (uint32_t m = (v->w > v->h ? v->w : v->h); m > 1; m >>= 1) maxlv++;
    if (levels > maxlv) levels = maxlv;
    uint32_t layers = v->layers ? v->layers : 1;
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t w = mip(v->w, l), h = v->type == VK_IMAGE_TYPE_1D ? 1 : mip(v->h, l), dz = mip(v->depth3d, l);
        uint64_t pitch = (uint64_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
        // in parts of at most STAGE_PIECE (inside a draw, whose data shares the spare block with them, a quarter of it):
        // whole slices, or block rows of one
        uint64_t slice = pitch * rows, piece = g_in_op ? STAGE_PIECE / 4 : STAGE_PIECE;
        uint32_t cz = slice >= piece ? 1 : slice * dz <= piece ? dz : (uint32_t)(piece / slice);
        uint32_t cy = slice <= piece ? (uint32_t)rows : pitch >= piece ? 1 : (uint32_t)(piece / pitch);
        VkImageAspectFlags asp = v->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? v->aspect : (v->tf.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT);
        for (uint32_t y = 0; y < layers; y++) for (uint32_t z0 = 0; z0 < dz; z0 += cz) for (uint32_t y0 = 0; y0 < rows; y0 += cy) {
            uint32_t nz = dz - z0 < cz ? dz - z0 : cz, ny = (uint32_t)rows - y0 < cy ? (uint32_t)rows - y0 : cy;
            uint64_t bytes = pitch * ny * nz;
            VkBuffer buf;
            uint64_t off;
            if ((cz < dz || cy < rows) && stage_active >= (24ull << 20) && g_recording && !g_in_op && !g_occ_open) {
                cb_flush();   // (a large image drains the blocks it has filled instead of asking for more)
                cb_begin();
            }
            uint8_t *p = stage_upload(bytes, &buf, &off);
            ff_perf.upload_bytes += bytes, ff_perf.staged_bytes -= (bytes + 15) & ~15ull;
            if (!p) {   // (memory out and the draw's own data fills the spare block)
                if (!v->compressed && v->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                    VkClearColorValue cv = {{0}};
                    VkImageSubresourceRange r = {v->aspect, l, 1, y, 1};
                    vkCmdClearColorImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
                }
                z0 = dz - cz, y0 = (uint32_t)rows;   // the next layer
                continue;
            }
            if (nvn_deswizzle_part(&v->desc, l, y, z0, nz, y0, ny, (const void *)(uintptr_t)v->addr, p, pitch) != 0) {
                memset(p, 0, bytes);
            } else if (v->tf.d24) {
                d24_to_float(p, bytes);
            } else if (v->tf.ideal == v->tf.vk) {
                dg_upload_clean(v->tf.vk, p, bytes);   // diag: NaN / Inf in float storage -> 0 (diag_nan_guard)
            }
            uint32_t top = y0 * (uint32_t)bh, high = ny * (uint32_t)bh;
            VkBufferImageCopy bic = {off, 0, 0, {asp, l, y, 1}, {0, (int32_t)top, (int32_t)z0}, {w, h - top < high ? h - top : high, nz}};
            vkCmdCopyBufferToImage(g_cb, buf, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
        }
    }
    barrier();
    v->from_guest = 1;
}

// A 2D (array) view of one level and a layer range, for rendering
static VkImageView view_make(VTex *v, uint32_t level, uint32_t layer, uint32_t nlayers, int kind);
static VkImageView tex_view(VTex *v, uint32_t level, uint32_t layer, uint32_t nlayers) {
    for (int i = 0; i < v->nviews; i++)
        if (v->views[i].level == level && v->views[i].layer == layer && v->views[i].nlayers == nlayers &&
            v->views[i].kind == 0)
            return v->views[i].v;
    return view_make(v, level, layer, nlayers, 0);
}

// An attachment view: for a 3D image the slices [layer, layer + nlayers) of a level as a 2D (array) view (the image
// is 2D-array compatible), otherwise tex_view's.
static VkImageView att_view(VTex *v, uint32_t level, uint32_t layer, uint32_t nlayers) {
    if (v->type != VK_IMAGE_TYPE_3D) return tex_view(v, level, layer, nlayers);
    uint32_t d = mip(v->depth3d, level);
    if (layer >= d) layer = d - 1;
    if (!nlayers || layer + nlayers > d) nlayers = d - layer;
    for (int i = 0; i < v->nviews; i++)
        if (v->views[i].level == level && v->views[i].layer == layer && v->views[i].nlayers == nlayers &&
            v->views[i].kind == 1)
            return v->views[i].v;
    return view_make(v, level, layer, nlayers, 1);
}

static VkImageView view_make(VTex *v, uint32_t level, uint32_t layer, uint32_t nlayers, int kind) {
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = v->img;
    vci.viewType = v->type == VK_IMAGE_TYPE_1D           ? VK_IMAGE_VIEW_TYPE_1D
                 : v->type == VK_IMAGE_TYPE_3D && !kind ? VK_IMAGE_VIEW_TYPE_3D
                 : nlayers > 1                          ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                        : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = v->tf.vk;
    int whole3d = v->type == VK_IMAGE_TYPE_3D && !kind;
    vci.subresourceRange = (VkImageSubresourceRange){v->aspect, level, 1, whole3d ? 0 : layer, whole3d ? 1 : nlayers};
    VkImageView view;
    VKCHECK(vkCreateImageView(g.dev, &vci, NULL, &view));
    if (v->nviews == 16) {
        // The oldest goes once the recording that may use it has run (a cube map's 8 levels x 6 faces are rendered
        // and cleared in one submission; destroying the view at once left lavapipe clearing through a dead view:
        // SIGSEGV in a memset on its worker thread, the first gameplay load).
        view_retire(v->views[0].v);
        memmove(v->views, v->views + 1, sizeof v->views[0] * 15);
        v->nviews = 15;
    }
    v->views[v->nviews++] = (View){(uint8_t)level, (uint8_t)kind, (uint16_t)layer, (uint16_t)nlayers, view};
    return view;
}

// ---------------------------------------------------------------- replay state
static struct {
    p_set_rt rt;
    int has_rt, rendering;
    int gs;      // FF: the bound program has a geometry stage (not run: its layer is the instance index, see op_draw)
    int layer_cap;   // FF: the pass has a 3D or array colour target (could be rendered layered)
    int layered;     // FF: the pass is layered (begun with a geometry stage bound): every slice / layer of its targets
    VTex *ct[8], *dt;
    uint32_t pass_w, pass_h, pass_layers;
    VkFormat cfmt[8], dfmt;
    int ncolor, samples;
    float vp[6];
    int has_vp;
    p_scissor sc;
    int has_sc;
    uint32_t va[16];
    vs_st vs[16];
    NVNbufferRange vb[16];
    uint64_t prog;
    int64_t copy_stride;
    int render_off;
    // game shaders: per-stage program code (vs, fs, cs) and the bindings and fixed-function state the pipelines read
    p_prog_stage sh[3];
    p_bind_buf ubo[6][18], ssbo[6][16];   // [NVN stage][slot]
    uint64_t tex[6][128], samp[6][32], img[6][16];
    blend_st blend[8];
    color_st color;
    chmask_st chmask;
    ms_st ms;
    poly_st poly;
    ds_st ds;
    float point_size, depth_range[2], blend_color[4];
    uint32_t st_vmask[2], st_wmask[2], st_ref[2];   // stencil [front, back]
    p_poly_offset poff;
    int depth_clamp, raster_discard;
    p_prim_restart restart;
    int dbounds_en;      // FF: nvnCommandBufferSetDepthBounds (bind-state kind 7)
    float dbounds[2];
    int state_init;
} S;

static uint64_t g_key_rev = 1;  // moves when state a pipeline key is made of changes (draw_real), or a pass begins
// NVN's state defaults (TotK vk_pipeline.c vk_pipe_state_defaults)
static void state_defaults(void) {
    for (int i = 0; i < 8; i++)
        S.blend[i] = (blend_st){(uint64_t)i, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE,
                                NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_EQUATION_ADD};
    S.color = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS};
    S.chmask.mask = 0xffffffffu;
    memset(&S.ms, 0, sizeof S.ms);
    S.ms.enable = 1;
    S.poly = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    S.ds = (ds_st){0, 1, NVN_DEPTH_FUNC_LESS, 0, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_FUNC_ALWAYS, NVN_STENCIL_OP_KEEP,
                   NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP, NVN_STENCIL_OP_KEEP};
    S.point_size = 1.0f;
    S.depth_range[0] = 0.0f, S.depth_range[1] = 1.0f;
    S.dbounds_en = 0, S.dbounds[0] = 0.0f, S.dbounds[1] = 1.0f;
    for (int i = 0; i < 2; i++) S.st_vmask[i] = S.st_wmask[i] = 0xff, S.st_ref[i] = 0;
    g_key_rev++;
    S.state_init = 1;
}

static void pass_dump(void);   // FF_GFX_PASS_DUMP (below be_present)
static int rq_wait_fence(uint64_t value, uint64_t timeout_ns);   // (the replay queue, above gfx_vulkan_backend)
static int pd_frame_on(void);
static uint32_t g_pass_draws;   // draws recorded in the current pass (FF_GFX_PASS_DUMP)

// ---- frame generation hook (gfx/framegen/framegen.h; owned by the frame generation work): hands the pass that just
// ended to framegen_pass_end, which copies the game's velocity and depth and its picture before the UI from it.
// Only plain 2D single-level single-sample images are handed over.
static void fg_image(const VTex *v, FgImage *o) {
    if (v && v->img && v->type == VK_IMAGE_TYPE_2D && v->samples <= 1 && v->img_levels == 1 && v->layers <= 1)
        *o = (FgImage){v->img, v->tf.vk, v->w, v->h};
}
static void fg_record(VkCommandBuffer cb, const void *p) { framegen_pass_end(cb, p); }
static void fg_pass_end(void) {
    FgPass p;
    memset(&p, 0, sizeof p);
    p.ncolor = S.ncolor > 8 ? 8 : S.ncolor;
    for (int i = 0; i < p.ncolor; i++) fg_image(S.ct[i], &p.color[i]);
    fg_image(S.dt, &p.depth);
    p.draws = g_pass_draws, p.w = S.pass_w, p.h = S.pass_h;
    if (S.has_vp) memcpy(p.vp, S.vp, sizeof p.vp);   // (x, y, w, h: rows y .. y+h from the top either way)
    rc_call(fg_record, &p, sizeof p);
}

static void end_rendering(void) {
    if (!S.rendering) return;
    occ_close();
    vkCmdEndRendering(g_cb);
    S.rendering = 0;
    barrier();
    if (dg_on) dg_pass_end();   // diag: pass GPU time, capture thumbnails
    pass_dump();
    if (framegen_capturing()) fg_pass_end(), D.valid = 0;   // frame generation hook (above); (its own state)
    g_pass_draws = 0;
    g_kick_ok = 1;
}

static void view_of(const view_t *v, int has, uint32_t *level, uint32_t *layer, uint32_t *nlayers) {
    *level = has && v->set_levels ? v->base_level : 0;
    *layer = has && v->set_layers ? v->min_layer : 0;
    *nlayers = has && v->set_layers && v->nlayers ? v->nlayers : 1;
}

// Starts a pass on the bound render targets; 0 when there is nothing renderable bound.
static void rt_seen(VTex *v) {   // one more present in which the game renders into this image
    uint64_t now = st.presents + 1;
    if (v->rt_at == now) return;
    v->rt_run = v->rt_at && now - v->rt_at <= 2 ? v->rt_run + 1 : 1;
    v->rt_at = now;
}

static int begin_rendering(void) {
    if (S.rendering) return 1;
    if (!S.has_rt) return 0;
    VkRenderingAttachmentInfo ca[8], da, sa;
    memset(ca, 0, sizeof ca);
    uint32_t w = UINT32_MAX, h = UINT32_MAX, layers = UINT32_MAX;
    int n = S.rt.n > 8 ? 8 : S.rt.n, any = 0;
    S.ncolor = n;
    S.layer_cap = 0;
    S.samples = 1;
    for (int i = 0; i < n; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = VK_NULL_HANDLE;
        S.cfmt[i] = VK_FORMAT_UNDEFINED;
        VTex *v = S.rt.color[i] ? tex_get(S.rt.color[i]) : NULL;
        S.ct[i] = v && v->color_rt ? v : NULL;
        if (!S.ct[i]) continue;
        v->gpu_written = 1, v->by_rt = 1, v->write_at = st.presents + 1;
        rt_seen(v);
        uint32_t lv, ly, nl;
        view_of(&S.rt.cview[i], S.rt.has_cview[i], &lv, &ly, &nl);
        uint32_t all = v->type == VK_IMAGE_TYPE_3D ? mip(v->depth3d, lv) : v->layers ? v->layers : 1;
        if (all > 1) S.layer_cap = 1;
        // NVN renders a geometry stage's layer output into every slice of a 3D target (or layer of an array) bound
        // without a layer range; the geometry stage is not run here, its vertex stage writes the layer (see
        // spirv_add_layer), so the pass is layered over them all. A view's layer range with no count (UE's volume
        // targets: SetLayers(0, 0)) is the rest of them.
        if (S.gs && all > 1 && !(S.rt.has_cview[i] && S.rt.cview[i].set_layers && S.rt.cview[i].nlayers) && ly < all)
            nl = all - ly;
        ca[i].imageView = att_view(v, lv, ly, nl);
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        S.cfmt[i] = v->tf.vk;
        S.samples = v->samples > 1 ? v->samples : 1;
        if (mip(v->w, lv) < w) w = mip(v->w, lv);
        if (mip(v->h, lv) < h) h = mip(v->h, lv);
        if (nl < layers) layers = nl;
        any = 1;
    }
    S.dt = S.rt.depth ? tex_get(S.rt.depth) : NULL;
    if (S.dt && !S.dt->ds_rt) S.dt = NULL;
    if (S.dt) S.dt->gpu_written = 1, S.dt->by_rt = 1, S.dt->write_at = st.presents + 1;
    S.dfmt = VK_FORMAT_UNDEFINED;
    memset(&da, 0, sizeof da);
    memset(&sa, 0, sizeof sa);
    if (S.dt) {
        uint32_t lv, ly, nl;
        view_of(&S.rt.dview, S.rt.has_dview, &lv, &ly, &nl);
        da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        da.imageView = tex_view(S.dt, lv, ly, nl);
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        sa = da;
        S.dfmt = S.dt->tf.vk;
        if (!any) S.samples = S.dt->samples > 1 ? S.dt->samples : 1;
        if (mip(S.dt->w, lv) < w) w = mip(S.dt->w, lv);
        if (mip(S.dt->h, lv) < h) h = mip(S.dt->h, lv);
        if (nl < layers) layers = nl;
        any = 1;
    }
    if (!any) return 0;
    if (trace_on()) {
        for (int i = 0; i < n; i++)
            if (S.ct[i]) {
                uint32_t lv, ly, nl;
                view_of(&S.rt.cview[i], S.rt.has_cview[i], &lv, &ly, &nl);
                rt_log("vk trace: pass colour %d: %#llx %ux%u fmt %#x samples %d levels %u layers %u view lv %u ly %u nl %u", i,
                       (unsigned long long)S.ct[i]->addr, S.ct[i]->w, S.ct[i]->h, S.ct[i]->fmt, S.ct[i]->samples,
                       S.ct[i]->img_levels, S.ct[i]->layers, lv, ly, nl);
            }
        if (S.dt) {
            uint32_t lv, ly, nl;
            view_of(&S.rt.dview, S.rt.has_dview, &lv, &ly, &nl);
            rt_log("vk trace: pass depth: %#llx %ux%u fmt %#x samples %d levels %u layers %u view lv %u ly %u nl %u",
                   (unsigned long long)S.dt->addr, S.dt->w, S.dt->h, S.dt->fmt, S.dt->samples, S.dt->img_levels,
                   S.dt->layers, lv, ly, nl);
        }
        rt_log("vk trace: pass %ux%u layers %u", w, h, layers);
    }
    S.pass_w = w;
    S.pass_h = h;
    S.pass_layers = layers;
    S.layered = S.gs && layers > 1;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = (VkRect2D){{0, 0}, {w, h}};
    ri.layerCount = layers;
    ri.colorAttachmentCount = (uint32_t)n;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = S.dt && S.dt->tf.depth ? &da : NULL;
    ri.pStencilAttachment = S.dt && S.dt->tf.stencil ? &sa : NULL;
    if (dg_on) dg_pass_begin();   // diag: the pass list, its GPU timestamp
    barrier();
    vkCmdBeginRendering(g_cb, &ri);
    S.rendering = 1;
    g_key_rev++;   // (its formats)
    return 1;
}

static VkRect2D scissor_rect(void) {
    int64_t x0 = 0, y0 = 0, x1 = S.pass_w, y1 = S.pass_h;
    if (S.has_sc) {
        if (S.sc.x > x0) x0 = S.sc.x;
        if (S.sc.y > y0) y0 = S.sc.y;
        if ((int64_t)S.sc.x + S.sc.w < x1) x1 = (int64_t)S.sc.x + S.sc.w;
        if ((int64_t)S.sc.y + S.sc.h < y1) y1 = (int64_t)S.sc.y + S.sc.h;
    }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}

// ---------------------------------------------------------------- clears
static void op_clear_color(const p_clear_color *c) {
    st.clears++;
    if (S.render_off || !begin_rendering()) { st.skip_no_rt++; return; }
    int i = c->index;
    if (i < 0 || i >= S.ncolor || !S.ct[i] || (c->mask & 0xf) == 0) return;
    if ((c->mask & 0xf) != 0xf) LOG_ONCE("vk: colour clear with channel mask %#x clears every channel", c->mask);
    VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)i};
    memcpy(a.clearValue.color.float32, c->rgba, 16);
    VkClearRect r = {scissor_rect(), 0, S.pass_layers};
    if (r.rect.extent.width && r.rect.extent.height) vkCmdClearAttachments(g_cb, 1, &a, 1, &r);
}

static void op_clear_ds(const p_clear_ds *c) {
    st.clears++;
    if (S.render_off || !begin_rendering() || !S.dt) return;
    VkImageAspectFlags asp = 0;
    if (c->depth_mask && S.dt->tf.depth) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((c->stencil_mask & 0xff) && S.dt->tf.stencil) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!asp) return;
    float d = c->depth < 0.0f ? 0.0f : c->depth > 1.0f ? 1.0f : c->depth;
    VkClearAttachment a = {asp, 0};
    a.clearValue.depthStencil = (VkClearDepthStencilValue){d, (uint32_t)c->stencil & 0xff};
    VkClearRect r = {scissor_rect(), 0, S.pass_layers};
    if (r.rect.extent.width && r.rect.extent.height) vkCmdClearAttachments(g_cb, 1, &a, 1, &r);
}

// ---------------------------------------------------------------- copies
// The subresource a copy region addresses: level from the view, layers from the view plus zoffset for layered
// targets, z offset and depth for 3D ones.
typedef struct { uint32_t level, layer, nlayers; int32_t x, y, z; uint32_t w, h, d; } Sub;
static int sub_of(const VTex *v, const view_t *view, int has_view, const NVNcopyRegion *r, Sub *s) {
    uint32_t nl;
    view_of(view, has_view, &s->level, &s->layer, &nl);
    s->x = r->xoffset;
    s->y = r->yoffset;
    s->w = r->width > 0 ? (uint32_t)r->width : 1;
    s->h = r->height > 0 ? (uint32_t)r->height : 1;
    uint32_t d = r->depth > 0 ? (uint32_t)r->depth : 1;
    if (v->type == VK_IMAGE_TYPE_3D) {
        s->z = r->zoffset;
        s->d = d;
        s->nlayers = 1;
    } else {
        s->z = 0;
        s->d = 1;
        s->layer += (uint32_t)(r->zoffset > 0 ? r->zoffset : 0);
        s->nlayers = d;
        if (v->type == VK_IMAGE_TYPE_1D && v->layers > 1) {   // 1D arrays: y is the layer
            s->layer += (uint32_t)s->y;
            s->nlayers = s->h;
            s->y = 0;
            s->h = 1;
        }
    }
    uint32_t lw = mip(v->w, s->level), lh = v->type == VK_IMAGE_TYPE_1D ? 1 : mip(v->h, s->level);
    if (s->level >= (v->levels ? v->levels : 1) || s->x < 0 || s->y < 0 || (uint32_t)s->x >= lw || (uint32_t)s->y >= lh)
        return 0;
    if (s->x + s->w > lw) s->w = lw - (uint32_t)s->x;
    if (s->y + s->h > lh) s->h = lh - (uint32_t)s->y;
    if (s->layer + s->nlayers > (v->layers ? v->layers : 1)) return 0;
    return 1;
}

static VkImageAspectFlags copy_aspect(const VTex *v) {
    if (v->aspect == VK_IMAGE_ASPECT_COLOR_BIT) return v->aspect;
    return v->tf.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
}

// A copy larger than STAGE_PIECE between guest memory and an image, slice by slice (or layer by layer) in parts of block
// rows. src: into the image, else dst: out of it. pitch: bytes per row in staging, gpitch: in guest memory; texels: the
// staging's row length for Vulkan (0: tight).
static void copy_parts(VTex *v, const Sub *s, const uint8_t *src, uint8_t *dst, uint64_t pitch, uint64_t gpitch, uint64_t rows,
                       int bh, uint32_t texels) {
    uint64_t cy = pitch >= STAGE_PIECE ? 1 : STAGE_PIECE / pitch;
    for (uint32_t k = 0; k < s->d * s->nlayers; k++)
        for (uint64_t y0 = 0; y0 < rows; y0 += cy) {
            uint64_t ny = rows - y0 < cy ? rows - y0 : cy, at = (k * rows + y0) * gpitch, off;
            VkBuffer buf;
            uint32_t top = (uint32_t)y0 * (uint32_t)bh, high = (uint32_t)ny * (uint32_t)bh;
            if (src && stage_active >= (24ull << 20) && g_recording && !g_in_op && !g_occ_open) cb_flush(), cb_begin();
            uint8_t *p = stage_try(pitch * ny, 16, &buf, &off);
            if (!p) { st.skip_mem++; return; }
            if (src) {
                if (v->tf.d24) memcpy(p, src + at, pitch * ny), d24_to_float(p, pitch * ny);
                else cj_copy(p, src + at, pitch * ny);
            }
            VkBufferImageCopy bic = {off, texels, 0, {copy_aspect(v), s->level, s->layer + (s->d > 1 ? 0 : k), 1},
                                     {s->x, s->y + (int32_t)top, s->z + (int32_t)(s->d > 1 ? k : 0)},
                                     {s->w, s->h - top < high ? s->h - top : high, 1}};
            barrier();
            if (src) vkCmdCopyBufferToImage(g_cb, buf, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
            else vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &bic);
            barrier();
            if (!src) readback_guest((Readback){dst + at, p, ny, pitch, gpitch, pitch, v->tf.d24});
        }
}

static void op_copy_b2t(const p_copy_b2t *o) {
    st.copies++;
    VTex *v = tex_get(o->tex);
    Sub s;
    if (v) v->gpu_written = 1, v->by_copy = 1, v->write_at = st.presents + 1;
    if (!v || !sub_of(v, &o->view, o->has_view, &o->r, &s)) return;
    if (v->tf.astc_bw || v->tf.expand_rgb || (v->tf.depth && v->tf.stencil)) {
        LOG_ONCE("vk: buffer-to-texture copy into format %#x is not converted yet: skipped", v->fmt);
        return;
    }
    int bw, bh, bpb = nvn_fmt_bpb(v->fmt, &bw, &bh);
    uint64_t row = (uint64_t)((s.w + bw - 1) / bw) * bpb, rows = (s.h + bh - 1) / bh;
    uint64_t pitch = S.copy_stride > 0 ? (uint64_t)S.copy_stride : row;
    if (pitch % bpb) { LOG_ONCE("vk: copy row stride %llu is not a multiple of the texel block", (unsigned long long)pitch); return; }
    uint64_t slices = s.d * s.nlayers, bytes = pitch * rows * slices;
    if (!guest_src(o->src, bytes)) { st.skip_mem++; return; }
    end_rendering();
    VkBuffer buf;
    uint64_t off;
    // placed storage: the copy reads it in place (offsets a multiple of the block and of 4); else a staged snapshot
    if (!v->tf.d24 && placed_buf(o->src, bytes, &buf, &off) && off % (uint64_t)bpb == 0 && off % 4 == 0) {
        rs_add(&g_hr, o->src, bytes);
        g_pl_direct++;
    } else {
        const uint8_t *src = cpu_src(o->src, bytes);
        if (bytes > STAGE_PIECE) {
            copy_parts(v, &s, src, NULL, pitch, pitch, rows, bh, (uint32_t)(pitch / bpb * bw));
            return;
        }
        uint8_t *p = stage(bytes, &buf, &off);
        if (v->tf.d24) memcpy(p, src, bytes), d24_to_float(p, bytes);
        else cj_copy(p, src, bytes);
    }
    VkBufferImageCopy bic = {off, (uint32_t)(pitch / bpb * bw), (uint32_t)(rows * bh),
                             {copy_aspect(v), s.level, s.layer, s.nlayers}, {s.x, s.y, s.z}, {s.w, s.h, s.d}};
    barrier();
    vkCmdCopyBufferToImage(g_cb, buf, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
    barrier();
}

static void op_copy_t2b(const p_copy_b2t *o) {
    st.copies++;
    VTex *v = tex_get(o->tex);
    Sub s;
    if (!v || !sub_of(v, &o->view, o->has_view, &o->r, &s)) return;
    if (v->tf.astc_bw || v->tf.expand_rgb || (v->tf.depth && v->tf.stencil)) return;
    int bw, bh, bpb = nvn_fmt_bpb(v->fmt, &bw, &bh);
    uint64_t row = (uint64_t)((s.w + bw - 1) / bw) * bpb, rows = (s.h + bh - 1) / bh;
    uint64_t pitch = S.copy_stride > 0 ? (uint64_t)S.copy_stride : row;
    uint64_t slices = s.d * s.nlayers, bytes = pitch * rows * slices;
    uint8_t *dst = (uint8_t *)(uintptr_t)o->src;   // p_copy_b2t.src holds the destination address for T2B
    if (!guest_src(o->src, bytes)) { st.skip_mem++; return; }
    skip_clear(o->src, bytes);
    end_rendering();
    VkBuffer buf;
    uint64_t off;
    if (!v->tf.d24 && pitch % (uint64_t)bpb == 0 && placed_buf(o->src, bytes, &buf, &off) && off % (uint64_t)bpb == 0 &&
        off % 4 == 0) {   // into placed storage in place
        VkBufferImageCopy bic = {off, (uint32_t)(pitch / bpb * bw), (uint32_t)(rows * bh),
                                 {copy_aspect(v), s.level, s.layer, s.nlayers}, {s.x, s.y, s.z}, {s.w, s.h, s.d}};
        barrier();
        vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &bic);
        barrier();
        rs_add(&g_hw, o->src, bytes);
        g_pl_direct++;
        return;
    }
    if (row * rows * slices > STAGE_PIECE) {
        copy_parts(v, &s, NULL, dst, row, pitch, rows, bh, 0);
        return;
    }
    uint8_t *p = stage(row * rows * slices, &buf, &off);
    VkBufferImageCopy bic = {off, 0, 0, {copy_aspect(v), s.level, s.layer, s.nlayers}, {s.x, s.y, s.z}, {s.w, s.h, s.d}};
    barrier();
    vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &bic);
    barrier();
    readback_guest((Readback){dst, p, rows * slices, row, pitch, row, v->tf.d24});
}

static void op_copy_t2t(const p_copy_t2t *o) {
    st.copies++;
    VTex *a = tex_get(o->src), *b = tex_get(o->dst);
    Sub sa, sb;
    if (b) b->gpu_written = 1, b->write_at = st.presents + 1;
    if (!a || !b || !sub_of(a, &o->sv, o->has_sv, &o->sr, &sa) || !sub_of(b, &o->dv, o->has_dv, &o->dr, &sb)) return;
    end_rendering();
    barrier();
    int abw, abh, bbw, bbh, abpb = nvn_fmt_bpb(a->fmt, &abw, &abh), bbpb = nvn_fmt_bpb(b->fmt, &bbw, &bbh);
    if (sa.w == sb.w && sa.h == sb.h && sa.d == sb.d && abpb == bbpb && abw == bbw && abh == bbh &&
        (a->aspect == b->aspect) && a->samples == b->samples) {
        uint32_t nl = sa.nlayers < sb.nlayers ? sa.nlayers : sb.nlayers;
        VkImageCopy ic = {{copy_aspect(a), sa.level, sa.layer, nl}, {sa.x, sa.y, sa.z},
                          {copy_aspect(b), sb.level, sb.layer, nl}, {sb.x, sb.y, sb.z}, {sa.w, sa.h, sa.d}};
        vkCmdCopyImage(g_cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    } else if (a->blit_src && b->blit_dst && a->samples <= 1 && b->samples <= 1 && a->aspect == b->aspect) {
        uint32_t nl = sa.nlayers < sb.nlayers ? sa.nlayers : sb.nlayers;
        VkImageBlit ib = {{copy_aspect(a), sa.level, sa.layer, nl},
                          {{sa.x, sa.y, sa.z}, {sa.x + (int32_t)sa.w, sa.y + (int32_t)sa.h, sa.z + (int32_t)sa.d}},
                          {copy_aspect(b), sb.level, sb.layer, nl},
                          {{sb.x, sb.y, sb.z}, {sb.x + (int32_t)sb.w, sb.y + (int32_t)sb.h, sb.z + (int32_t)sb.d}}};
        int linear = (o->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) && a->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !a->is_int;
        vkCmdBlitImage(g_cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ib,
                       linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    } else {
        LOG_ONCE("vk: texture copy %#x %ux%u -> %#x %ux%u has no Vulkan form here: skipped", a->fmt, sa.w, sa.h, b->fmt,
                 sb.w, sb.h);
    }
    barrier();
}

static void op_clear_tex(const p_clear_tex *o) {
    st.clears++;
    VTex *v = tex_get(o->tex);
    Sub s;
    if (v) v->gpu_written = 1, v->write_at = st.presents + 1;
    if (!v || !sub_of(v, &o->view, o->has_view, &o->r, &s) || v->compressed) return;
    end_rendering();
    barrier();
    uint32_t lw = mip(v->w, s.level), lh = mip(v->h, s.level);
    if (s.x == 0 && s.y == 0 && s.w == lw && s.h == lh && v->type != VK_IMAGE_TYPE_3D) {
        VkImageSubresourceRange r = {v->aspect, s.level, 1, s.layer, s.nlayers};
        if (v->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
            VkClearColorValue cv;
            memcpy(&cv, o->c.u, 16);
            vkCmdClearColorImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
        } else {
            VkClearDepthStencilValue dv = {o->c.f[0], o->c.u[1] & 0xff};
            vkCmdClearDepthStencilImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &r);
        }
    } else if (v->color_rt) {   // a part of the level: a pass on it and a rectangle clear
        VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = att_view(v, s.level, s.layer, s.nlayers);
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = (VkRect2D){{0, 0}, {lw, lh}};
        ri.layerCount = s.nlayers;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(g_cb, &ri);
        VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, 0};
        memcpy(&a.clearValue.color, o->c.u, 16);
        VkClearRect r = {{{s.x, s.y}, {s.w, s.h}}, 0, s.nlayers};
        vkCmdClearAttachments(g_cb, 1, &a, 1, &r);
        vkCmdEndRendering(g_cb);
    }
    barrier();
}

// ---------------------------------------------------------------- draws (debug shaders)
static VkFormat vertex_format(int f, int *is_float);   // below

typedef struct { VkFormat cfmt[8], dfmt, attr; int ncolor, samples, topo_class, has_stencil; VkPipeline p; } Pipe;
static Pipe g_pipes[256];
static int g_npipes;

static VkPipeline pipeline_for(VkFormat attr, int topo_class) {
    for (int i = 0; i < g_npipes; i++) {
        Pipe *p = &g_pipes[i];
        if (p->attr == attr && p->topo_class == topo_class && p->ncolor == S.ncolor && p->samples == S.samples &&
            p->dfmt == S.dfmt && !memcmp(p->cfmt, S.cfmt, sizeof p->cfmt[0] * (size_t)S.ncolor))
            return p->p;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_fs, "main", NULL}};
    VkVertexInputBindingDescription bd = {0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription ad = {0, 0, attr, 0};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &bd, 1, &ad};
    static const VkPrimitiveTopology classes[3] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 classes[topo_class], VK_FALSE};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)(S.samples > 1 ? S.samples : 1);
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cb[8];
    memset(cb, 0, sizeof cb);
    for (int i = 0; i < S.ncolor; i++)
        cb[i].colorWriteMask = i == 0 && S.cfmt[0] != VK_FORMAT_UNDEFINED && !is_int_format(S.cfmt[0]) ? 0xf : 0;
    VkPipelineColorBlendStateCreateInfo bs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE,
                                              VK_LOGIC_OP_COPY, (uint32_t)S.ncolor, cb, {0, 0, 0, 0}};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                            VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 4, dyn};
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = (uint32_t)S.ncolor;
    pr.pColorAttachmentFormats = S.cfmt;
    int has_d = S.dt && S.dt->tf.depth, has_s = S.dt && S.dt->tf.stencil;
    pr.depthAttachmentFormat = has_d ? S.dfmt : VK_FORMAT_UNDEFINED;
    pr.stencilAttachmentFormat = has_s ? S.dfmt : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    gci.stageCount = 2;
    gci.pStages = stages;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vp;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pDepthStencilState = &ds;
    gci.pColorBlendState = &bs;
    gci.pDynamicState = &dy;
    gci.layout = g_layout;
    VkPipeline pipe;
    VKCHECK(vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gci, NULL, &pipe));
    if (g_npipes < 256) {
        Pipe *p = &g_pipes[g_npipes++];
        memset(p, 0, sizeof *p);
        memcpy(p->cfmt, S.cfmt, sizeof p->cfmt);
        p->dfmt = S.dfmt;
        p->attr = attr;
        p->ncolor = S.ncolor;
        p->samples = S.samples;
        p->topo_class = topo_class;
        p->p = pipe;
    }
    return pipe;
}

static int draws_mode(void) {   // 0 skip, 1 clip-space flat colour, 2 pixel-space flat colour
    static int m = -1;
    if (m < 0) {
        const char *e = plat_getenv("FF_GFX_DRAWS");
        m = e && !strcmp(e, "skip") ? 0 : e && !strcmp(e, "pixels") ? 2 : 1;
    }
    return m;
}

static int topology(int prim, VkPrimitiveTopology *t, int *cls) {
    switch (prim) {
    case NVN_DRAW_PRIMITIVE_POINTS: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return 1;
    case NVN_DRAW_PRIMITIVE_LINES: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return 1;
    case NVN_DRAW_PRIMITIVE_LINE_STRIP: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return 1;
    case NVN_DRAW_PRIMITIVE_TRIANGLES: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return 1;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return 1;
    case NVN_DRAW_PRIMITIVE_TRIANGLE_FAN: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; *cls = 2; return 1;
    default: return 0;
    }
}

static int shaders_on(void);
// FF_GFX_FALLBACK=debug: a draw the game's shaders cannot do (a shader missing from the pack, a resource kind not
// handled) is drawn by the debug shaders, attribute 0 as clip-space xy in one flat colour per program. That shows where
// such draws are, but a full-screen pass whose positions are 0..1 becomes a flat rectangle over the bottom-right
// quadrant (the PS4 v01.01 clip). Default: such draws are skipped (counted in the fallback reasons).
static int fallback_debug(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = plat_getenv("FF_GFX_FALLBACK");
        on = e && !strcmp(e, "debug");
    }
    return on;
}
static int draw_real(int indexed, int prim, int first, int count, int base_vertex, int instances, int base_instance,
                     int itype, uint64_t ibuf);

static void op_draw(int indexed, const void *a) {
    st.draws++;
    int mode = draws_mode();
    if (!mode || S.render_off) { st.draws_skipped++; return; }
    int prim, count, first = 0, base_vertex = 0, instances, base_instance, itype = 0;
    uint64_t ibuf = 0;
    if (indexed) {
        const p_draw_idx *d = a;
        prim = d->prim, count = d->count, base_vertex = d->base_vertex, instances = d->instances;
        base_instance = d->base_instance, itype = d->itype, ibuf = d->ibuf;
    } else {
        const p_draw *d = a;
        prim = d->prim, first = d->first, count = d->count, instances = d->instances, base_instance = d->base_instance;
    }
    // Non-instanced NVN calls explicitly record one instance.
    if (instances <= 0 || count <= 0) { ff_perf.empty_draws++; return; }
    if (shaders_on()) {   // the game's shaders; when that cannot be done (counted) skipped, or with FF_GFX_FALLBACK=debug
        int r = draw_real(indexed, prim, first, count, base_vertex, instances, base_instance, itype, ibuf);
        if (r > 0) st.draws_done++;
        if (r >= 0) return;
        if (!fallback_debug() && !dg_markers()) { st.draws_skipped++; return; }   // (diag: diag_skip_markers)   // FF: no flat shapes over the screen (a missing shader)
    }
    VkPrimitiveTopology topo;
    int cls;
    if (!topology(prim, &topo, &cls)) { st.skip_prim++; LOG_ONCE("vk: draw primitive %d is not drawn by the debug path", prim); return; }
    va_st va;
    memcpy(&va, &S.va[0], 4);
    int isf = 0;
    VkFormat af = va.fmt ? vertex_format((int)va.fmt, &isf) : VK_FORMAT_UNDEFINED;
    if (af == VK_FORMAT_UNDEFINED || !isf) { st.skip_attr++; return; }
    uint32_t stream = va.stream;
    if (stream >= 16) { st.skip_attr++; return; }
    uint64_t vaddr = S.vb[stream].address, vsize = S.vb[stream].size;
    uint32_t stride = S.vs[stream].stride;
    // the vertex range the draw reads
    uint32_t lo = (uint32_t)first, hi = (uint32_t)first + (uint32_t)count;   // [lo, hi)
    uint32_t *idx32 = NULL;
    VkBuffer ib = VK_NULL_HANDLE;
    uint64_t ioff = 0;
    if (indexed) {
        int isz = itype == NVN_INDEX_TYPE_UNSIGNED_BYTE ? 1 : itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4;
        const uint8_t *src = cpu_src(ibuf, (uint64_t)count * isz);
        if (!src) { st.skip_mem++; return; }
        idx32 = (uint32_t *)stage_try((uint64_t)count * 4, 16, &ib, &ioff);
        if (!idx32) { st.skip_mem++; return; }
        lo = UINT32_MAX, hi = 0;
        for (int i = 0; i < count; i++) {
            uint32_t x = isz == 1 ? src[i] : isz == 2 ? ((const uint16_t *)src)[i] : ((const uint32_t *)src)[i];
            idx32[i] = x;
            if (x < lo) lo = x;
            if (x + 1 > hi) hi = x + 1;
        }
        int64_t blo = (int64_t)lo + base_vertex, bhi = (int64_t)hi + base_vertex;
        if (blo < 0) blo = 0;
        lo = (uint32_t)blo;
        hi = (uint32_t)(bhi > blo ? bhi : blo);
    }
    if (!begin_rendering()) { st.skip_no_rt++; return; }
    if (S.ncolor == 0 || !S.ct[0]) { st.draws_skipped++; return; }   // depth-only passes: nothing the debug path shows
    uint64_t need = (uint64_t)hi * stride + va.offset + 16;
    if (stride == 0) need = va.offset + 16;
    if (need > vsize) need = vsize;
    const uint8_t *vsrc = cpu_src(vaddr, need);
    if (!vsrc || need <= va.offset) { st.skip_mem++; return; }
    VkBuffer vb;
    uint64_t voff;
    uint8_t *vp = stage_try(need, 16, &vb, &voff);
    if (!vp) { st.skip_mem++; return; }
    memcpy(vp, vsrc, need);
    VkPipeline pipe = pipeline_for(af, cls);
    vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    D.valid = 0;   // (its static states replace the game pipelines' dynamic ones)
    VkViewport vpt = {0, 0, (float)S.pass_w, (float)S.pass_h, 0, 1};
    if (S.has_vp && S.vp[2] > 0 && S.vp[3] > 0) vpt = (VkViewport){S.vp[0], S.vp[1], S.vp[2], S.vp[3], 0, 1};
    vkCmdSetViewport(g_cb, 0, 1, &vpt);
    VkRect2D sc = scissor_rect();
    if (!sc.extent.width || !sc.extent.height) return;
    vkCmdSetScissor(g_cb, 0, 1, &sc);
    vkCmdSetPrimitiveTopology(g_cb, topo);
    VkDeviceSize boff = voff + va.offset, bstride = stride;
    vkCmdBindVertexBuffers2(g_cb, 0, 1, &vb, &boff, NULL, &bstride);
    struct { float color[4], rt[2]; uint32_t mode, pad; } pc;
    uint64_t hsh = (S.prog + 1) * 0x9E3779B97F4A7C15ull;
    pc.color[0] = 0.25f + (float)(hsh >> 56 & 0xff) / 340.0f;
    pc.color[1] = 0.25f + (float)(hsh >> 48 & 0xff) / 340.0f;
    pc.color[2] = 0.25f + (float)(hsh >> 40 & 0xff) / 340.0f;
    pc.color[3] = 1.0f;
    pc.rt[0] = (float)S.pass_w;
    pc.rt[1] = (float)S.pass_h;
    pc.mode = mode == 2;
    pc.pad = 0;
    vkCmdPushConstants(g_cb, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    occ_open();
    if (indexed) {
        vkCmdBindIndexBuffer(g_cb, ib, ioff, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(g_cb, (uint32_t)count, (uint32_t)instances, 0, base_vertex, 0);
    } else {
        vkCmdDraw(g_cb, (uint32_t)count, (uint32_t)instances, (uint32_t)first, 0);
    }
    st.draws_done++;
}

// ---------------------------------------------------------------- game shaders
// Draws and dispatches with the game's own Maxwell shaders, translated to SPIR-V by gfx_shader.c. Cut down from TotK
// Recomp (MIT, references/totk/runtime):
//   - binding model (vk_pipeline.c): one descriptor set, set 0; binding 0 is Ryujinx's support buffer shared by the
//     stages; the vertex stage keeps its bindings 1..n, the fragment stage's bindings b >= 1 move to b + n - 1 (SPIR-V
//     Binding decorations rewritten, spirv_rebind); constant buffers are UNIFORM_BUFFER, storage buffers STORAGE_BUFFER,
//     textures COMBINED_IMAGE_SAMPLER (UNIFORM_TEXEL_BUFFER for buffer textures, SAMPLED_IMAGE when separate), images
//     STORAGE_IMAGE (STORAGE_TEXEL_BUFFER for buffer images); fragment inputs the vertex stage does not write get
//     outputs added to it (spirv_add_outputs); spirv_fixup drops an unused interlock capability and a CullDistance
//     member past the device limit;
//   - NVN slots (vk_exec_draw.c): c0 is the driver bank (vk_c0_fill: storage tables at 0x110 / 0x510 / 0x310, compute
//     uniform table at 0x210 and dispatch size at 0x200, base instance at 0x644), c1 the program's compiler constants,
//     c3.. the uniform slots 0..; a storage buffer is the c0 table entry its address comes from (ssbo_slot) or an
//     address inside a user uniform block (ubo_ptr); the support buffer is support_fill without TotK's own fields;
//   - enum mappings and fixed-function state (blend factors / ops, compare and stencil ops, NVN state defaults).
// FF differences: no pipeline libraries, no push descriptors, no persistent buffer mirror: every buffer a draw reads
// is copied into the staging arena when the draw is replayed, as the debug path does (correct first). Storage the
// shaders write is copied back to guest memory once the GPU is done: the submission is flushed after such a draw or
// dispatch. FF also decodes c[2] texture handles in full (gfx_shader.c handle_slots): combined handles, separate
// texture + separate sampler handles, images. A draw that cannot run this way (no translation, a resource kind not
// handled) falls back to the debug shaders, counted by reason; FF_GFX_SHADERS=0 turns the game shaders off.
static VkFormat vk_vertex_format(int nvn_format, int *type);   // below

enum { FB_NO_PROGRAM, FB_XLATE, FB_PRIM, FB_RESOURCE, FB_PIPELINE, FB_N };
static const char *const fb_names[FB_N] = {"no vertex program", "translation failed", "primitive", "resource", "pipeline"};
// Storage a shader wrote in the copying path (staged, read back into guest memory when the submission is done):
// FF_GFX_WRITE_FLUSH=eager (the old way) ends the submission right after the draw / dispatch so that later work stages
// the new bytes; lazy (default) goes on recording and leaves it to the hazard check: a later CPU read of the range
// (staging for a draw, a buffer copy, an indirect draw's arguments) waits for the recorded work first (readback_guest
// records the range, cpu_src waits). Fewer submissions to the GPU and waits per frame.
static int write_flush_eager(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = ff_cfg("gfx_write_flush", "lazy");
        v = !strcmp(e, "eager");
        g_forward = !v && ff_cfg_on("gfx_forward", 1);
        rt_log("vk: forwarding of shader-written storage to later bindings: %s (FF_GFX_FORWARD)", g_forward ? "on" : "off");
        rt_log("vk: storage written by shaders: %s (FF_GFX_WRITE_FLUSH)", v ? "submission ends after each writer (eager)"
                                                                           : "read back at the next hazard or the end of the submission (lazy)");
    }
    return v;
}

static uint64_t fb_count[FB_N], g_real_draws, g_real_dispatches, g_dispatch_skips, g_flush_writes, g_direct_barriers;
static uint64_t g_gpu_ops;   // buffer copies and fills the replay recorded on the GPU

static uint64_t fnv(const void *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    return h;
}

// FF (replay speed): 8 bytes a step instead of fnv's one (the pipeline key is about 1 KiB and is hashed every draw)
static uint64_t hash64(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (; n >= 8; b += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    if (n) {
        uint64_t w = 0;
        memcpy(&w, b, n);
        h = (h ^ w) * 0xc4ceb9fe1a85ec53ull;
    }
    return h ^ (h >> 29);
}

// FF (replay speed): for tables of this run that compare the whole key as well; n is a multiple of 8. One step a
// cycle on Jaguar, where hash64's chain takes 9 (its imul alone 6).
static uint64_t hash_table(const void *p, size_t n) {
#ifdef __SSE4_2__
    const uint8_t *b = p;
    uint64_t w[3], h[3] = {n, 0x9E3779B9u, 0x85EBCA6Bu};
    for (; n >= 24; b += 24, n -= 24) {
        memcpy(w, b, 24);
        h[0] = _mm_crc32_u64(h[0], w[0]), h[1] = _mm_crc32_u64(h[1], w[1]), h[2] = _mm_crc32_u64(h[2], w[2]);
    }
    for (int i = 0; n >= 8; b += 8, n -= 8, i++) memcpy(w, b, 8), h[i] = _mm_crc32_u64(h[i], w[0]);
    uint64_t x = ((h[0] << 32 | h[1]) ^ h[2] * 0x9E3779B97F4A7C15ull) * 0xff51afd7ed558ccdull;
    return x ^ (x >> 32);
#else
    return hash64(p, n);
#endif
}

static int shaders_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = plat_getenv("FF_GFX_SHADERS");
        on = !(e && !strcmp(e, "0"));
    }
    return on;
}

static int fallback(int why) {
    if (dg_on) dg_skip(why);   // diag: the draw list, skip counts
    if (!fb_count[why]++)
        rt_log("vk: first draw %s because of: %s", fallback_debug() ? "on the debug shaders" : "skipped", fb_names[why]);
    if (pd_frame_on()) rt_log("vk: pass dump draw skipped: %s", fb_names[why]);
    return -1;
}

// ---- texture and sampler registrations (NVN texture / sampler pools; ids as the handles carry them)
typedef struct {
    tex_t t; view_t v; uint8_t has_v, valid;
    uint64_t epoch;
    uint32_t type;
    int storage;
    VkImageView cached;
    struct VTex *vt;   // the image of `cached` (valid while epoch == view_epoch: an image destruction moves it)
} TexReg;
typedef struct { samp_par p; uint8_t valid; VkSampler s; } SampReg;
static TexReg *g_treg;
static uint32_t g_ntreg;
// FF (replay speed): what the translator asks about a registration, two bytes an id (tex_answer, img_format_code), so
// that looking up a draw's textures does not read their registrations (over 200 bytes each, spread over more than the
// PS4's L2). g_treg_rev moves with every change (answers_memo).
static uint8_t (*g_tans)[2];
// And what a bind asks, an entry an id: the view reg_view found last (also kept in the registration), and the texel
// view texel_view gave last (good while the run, gen, and its staged copy, rev, last).
typedef struct { VkImageView v; uint32_t epoch, key, seen; } RegView;
typedef struct { VkBufferView v; uint64_t gen, rev, addr; uint32_t n, el; VkFormat f; } TexelView;   // addr, n, el, f: its range,
                                                       // bytes an element and format, kept from its registration on (el 0: not known yet)
static RegView *g_rview;
static TexelView *g_tview;
static uint64_t g_treg_rev = 1, g_sreg_rev = 1;   // g_sreg_rev: the same for the samplers
static uint8_t tex_answer(uint32_t id), img_format_code(uint32_t id);
static void tans_update(uint32_t id) {   // after a change of g_treg[id]
    g_treg_rev++;
    g_rview[id].v = VK_NULL_HANDLE, g_tview[id] = (TexelView){0};
    g_tans[id][0] = tex_answer(id), g_tans[id][1] = img_format_code(id);
}
static SampReg *g_sreg;
static VkSampler g_smp[1 << 12];   // sampler_get's answers: a line of them holds 8, one of g_sreg not even one
static uint32_t g_nsreg;
typedef struct { samp_par p; VkSampler s; } SampCache;
static SampCache *g_scache;
static int g_nscache, g_capscache;

static void be_texture_register(int id, const tex_t *t, const view_t *v) {
    if (id < 0 || id >= (1 << 20) || !t) return;
    plat_mutex_lock(&g_lock);
    if ((uint32_t)id >= g_ntreg) {
        uint32_t n = g_ntreg ? g_ntreg : 1024;
        while (n <= (uint32_t)id) n *= 2;
        g_treg = realloc(g_treg, sizeof *g_treg * n);
        memset(g_treg + g_ntreg, 0, sizeof *g_treg * (n - g_ntreg));
        g_tans = realloc(g_tans, sizeof *g_tans * n);
        memset(g_tans + g_ntreg, 0, sizeof *g_tans * (n - g_ntreg));
        g_rview = realloc(g_rview, sizeof *g_rview * n);
        memset(g_rview + g_ntreg, 0, sizeof *g_rview * (n - g_ntreg));
        g_tview = realloc(g_tview, sizeof *g_tview * n);
        memset(g_tview + g_ntreg, 0, sizeof *g_tview * (n - g_ntreg));
        g_ntreg = n;
    }
    TexReg *r = &g_treg[id];
    r->cached = VK_NULL_HANDLE;
    r->t = *t;
    r->has_v = v != NULL;
    if (v) r->v = *v;
    r->valid = 1;
    tans_update((uint32_t)id);
    plat_mutex_unlock(&g_lock);
}

static void be_sampler_register(int id, const samp_par *p) {
    if (id < 0 || id >= (1 << 12) || !p) return;
    plat_mutex_lock(&g_lock);
    if ((uint32_t)id >= g_nsreg) {
        uint32_t n = g_nsreg ? g_nsreg : 256;
        while (n <= (uint32_t)id) n *= 2;
        g_sreg = realloc(g_sreg, sizeof *g_sreg * n);
        memset(g_sreg + g_nsreg, 0, sizeof *g_sreg * (n - g_nsreg));
        g_nsreg = n;
    }
    g_sreg[id].p = *p;
    g_sreg[id].valid = 1;
    g_sreg[id].s = g_smp[id] = VK_NULL_HANDLE;   // looked up again on the next use
    g_sreg_rev++;
    plat_mutex_unlock(&g_lock);
}

static const TexReg *tex_reg(uint32_t id) { return id < g_ntreg && g_treg[id].valid ? &g_treg[id] : NULL; }

// ---- samplers (TotK vk_texture.c make_sampler, after LAS textures.c; no custom border colours, no TotK tuning)
static VkCompareOp nvn_compare(uint32_t f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }

static VkSampler make_sampler(const samp_par *d) {
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->minf;
    si.minFilter = mf == 1 || mf == 3 || mf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    const uint8_t wrap[3] = {d->ws, d->wt, d->wr};
    int border = 0;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
        case NVN_WRAP_MODE_CLAMP: case NVN_WRAP_MODE_CLAMP_TO_EDGE: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;   // MIRROR_CLAMP_TO_EDGE is an optional 1.2 feature
            break;
        case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            border = 1;
            break;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0], si.addressModeV = modes[1], si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= NVN_MIN_FILTER_LINEAR) si.maxLod = si.minLod + 0.25f;   // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    float lim = g.props.limits.maxSamplerLodBias;
    si.mipLodBias = d->lod_bias < -lim ? -lim : d->lod_bias > lim ? lim : d->lod_bias;
    if (d->aniso > 1 && g.feat.samplerAnisotropy) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = d->aniso < g.props.limits.maxSamplerAnisotropy ? d->aniso : g.props.limits.maxSamplerAnisotropy;
    }
    if (d->cmp_mode) si.compareEnable = VK_TRUE, si.compareOp = nvn_compare(d->cmp_func);
    if (border) {
        const float *b = d->border;
        si.borderColor = b[3] == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                       : b[0] == 1 && b[1] == 1 && b[2] == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                             : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        if (!(b[0] == 0 && b[1] == 0 && b[2] == 0) && !(b[0] == 1 && b[1] == 1 && b[2] == 1))
            LOG_ONCE("vk: sampler border colour (%g %g %g %g) approximated (no custom border colours)", b[0], b[1], b[2], b[3]);
    }
    if (d->reduction) LOG_ONCE("vk: sampler reduction mode %d is not applied (first)", d->reduction);
    VkSampler smp;
    VKCHECK(vkCreateSampler(g.dev, &si, NULL, &smp));
    return smp;
}

static VkSampler sampler_cached(const samp_par *p) {
    for (int i = 0; i < g_nscache; i++)
        if (!memcmp(&g_scache[i].p, p, sizeof *p)) return g_scache[i].s;
    if (g_nscache == g_capscache) g_scache = realloc(g_scache, sizeof *g_scache * (size_t)(g_capscache = g_capscache ? g_capscache * 2 : 64));
    g_scache[g_nscache].p = *p;
    g_scache[g_nscache].s = make_sampler(p);
    return g_scache[g_nscache++].s;
}

static VkSampler sampler_get(uint32_t id) {
    if (id < (1u << 12) && g_smp[id]) return g_smp[id];
    if (id < g_nsreg && g_sreg[id].valid) {
        if (!g_sreg[id].s) g_sreg[id].s = sampler_cached(&g_sreg[id].p);
        return g_smp[id] = g_sreg[id].s;
    }
    static samp_par def;   // unregistered id: linear, clamped
    static int init;
    if (!init) {
        memset(&def, 0, sizeof def);
        def.minf = NVN_MIN_FILTER_LINEAR, def.magf = NVN_MAG_FILTER_LINEAR;
        def.ws = def.wt = def.wr = NVN_WRAP_MODE_CLAMP_TO_EDGE;
        def.lod_max = 1000.0f;
        init = 1;
    }
    static VkSampler fallback_sampler;
    if (!fallback_sampler) fallback_sampler = sampler_cached(&def);
    return fallback_sampler;
}

// ---- shader views of textures
static VkComponentSwizzle swz_of(int nvn_sel, const TexVkFormat *tf) {
    switch (nvn_sel) {
    case NVN_TEXTURE_SWIZZLE_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case NVN_TEXTURE_SWIZZLE_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: break;
    }
    int c = nvn_sel - NVN_TEXTURE_SWIZZLE_R;   // 0..3: the NVN component R..A
    if (c < 0 || c > 3) return VK_COMPONENT_SWIZZLE_IDENTITY;
    if (c == 3 && tf->alpha_one) return VK_COMPONENT_SWIZZLE_ONE;
    if (tf->chan[0]) c = tf->chan[c] - NVN_TEXTURE_SWIZZLE_R;   // the image component holding it
    return (VkComponentSwizzle)(VK_COMPONENT_SWIZZLE_R + (c & 3));
}

static VkImageView tex_sview(VTex *v, VkImageViewType vt, VkImageAspectFlags aspect, uint32_t lv0, uint32_t nlv,
                             uint32_t ly0, uint32_t nly, VkComponentMapping cm) {
    uint32_t k[4] = {(uint32_t)vt | aspect << 8, lv0 | nlv << 16, ly0 | nly << 16,
                     (uint32_t)cm.r | (uint32_t)cm.g << 8 | (uint32_t)cm.b << 16 | (uint32_t)cm.a << 24};
    for (int i = 0; i < v->nsv; i++)
        if (!memcmp(v->sv[i].k, k, sizeof k)) return v->sv[i].v;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = v->img;
    vci.viewType = vt;
    vci.format = v->tf.vk;
    vci.components = cm;
    vci.subresourceRange = (VkImageSubresourceRange){aspect, lv0, nlv, ly0, nly};
    VkImageView view;
    if (vkCreateImageView(g.dev, &vci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (v->nsv == v->capsv) v->sv = realloc(v->sv, sizeof *v->sv * (size_t)(v->capsv = v->capsv ? v->capsv * 2 : 4));
    memcpy(v->sv[v->nsv].k, k, sizeof k);
    v->sv[v->nsv++].v = view;
    return view;
}

// Ryujinx SamplerType (res type): 1 1D, 2 buffer, 3 2D, 4 3D, 5 cube | 0x100 array | 0x200 multisample | 0x400 shadow
static VkImageViewType view_type_of(uint32_t type) {
    int arr = (type & 0x100) != 0;
    switch (type & 0xff) {
    case 1: return arr ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case 4: return VK_IMAGE_VIEW_TYPE_3D;
    case 5: return arr ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    default: return arr ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
}

// Dummy images for slots with nothing usable bound: zero texels, every view type (1x1; cube-compatible, 6 layers).
static struct { VkImage img[3]; VkDeviceMemory mem[3]; VkImageView view[8][2]; } DM;   // [view type][storage]

static VkImageView dummy_view(VkImageViewType vt, int ms, int storage) {
    (void)ms;
    if (vt > VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) vt = VK_IMAGE_VIEW_TYPE_2D;
    if (DM.view[vt][storage]) return DM.view[vt][storage];
    int k = vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 0 : vt == VK_IMAGE_VIEW_TYPE_3D ? 1 : 2;
    if (!DM.img[k]) {
        end_rendering();
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.flags = k == 2 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ici.imageType = k == 0 ? VK_IMAGE_TYPE_1D : k == 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = (VkExtent3D){1, 1, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = k == 2 ? 6 : 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VKCHECK(vkCreateImage(g.dev, &ici, NULL, &DM.img[k]));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, DM.img[k], &mr);
        int mt = pick_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) mt = pick_memory(mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt};
        VKCHECK(vkAllocateMemory(g.dev, &mai, NULL, &DM.mem[k]));
        VKCHECK(vkBindImageMemory(g.dev, DM.img[k], DM.mem[k], 0));
        cb_begin();
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                                   VK_QUEUE_FAMILY_IGNORED, DM.img[k], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
        vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                             NULL, 1, &ib);
        VkClearColorValue cv = {{0}};
        VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(g_cb, DM.img[k], VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
        barrier();
    }
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = DM.img[k];
    vci.viewType = vt;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t layers = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 6 : 1;
    vci.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VKCHECK(vkCreateImageView(g.dev, &vci, NULL, &DM.view[vt][storage]));
    return DM.view[vt][storage];
}

static uint64_t g_tex_dummy, g_tex_bound;

// The view a shader resource of type `type` reads of registered texture `id`; storage: an image (one level).
// NULL when there is no usable texture (the caller binds a dummy).
static VkImageView reg_view_uncached(uint32_t id, uint32_t type, int storage) {
    const TexReg *r = tex_reg(id);
    if (!r) return VK_NULL_HANDLE;
    if (S.rendering && !*tex_slot((uintptr_t)r->t.mem, &r->t.d)) end_rendering();   // a new image records its upload
    g_tex_for_write = storage;
    VTex *v = tex_get(&r->t);
    g_tex_for_write = 0;
    if (!v || !v->img) return VK_NULL_HANDLE;
    if (storage) v->gpu_written = 1, v->by_shader = 1, v->write_at = st.presents + 1;
    if (storage && !v->storage) { LOG_ONCE("vk: an image bound for storage has a format without storage support (%#x)", v->fmt); return VK_NULL_HANDLE; }
    VkImageViewType vt = view_type_of(type);
    const view_t *w = r->has_v ? &r->v : NULL;
    uint32_t levels = v->img_levels ? v->img_levels : 1;
    uint32_t lv0 = w && w->set_levels ? w->base_level : 0, nlv = w && w->set_levels && w->nlevels ? w->nlevels : levels - (lv0 < levels ? lv0 : 0);
    if (lv0 >= levels) lv0 = levels - 1;
    if (lv0 + nlv > levels) nlv = levels - lv0;
    if (storage) nlv = 1;
    uint32_t layers = v->layers ? v->layers : 1;
    uint32_t ly0 = w && w->set_layers ? w->min_layer : 0, nly = w && w->set_layers && w->nlayers ? w->nlayers : layers - (ly0 < layers ? ly0 : 0);
    if (ly0 >= layers) ly0 = layers - 1;
    if (ly0 + nly > layers) nly = layers - ly0;
    // the view type the shader declares must fit the image
    int ok = 1;
    switch (vt) {
    case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = v->type == VK_IMAGE_TYPE_1D; break;
    case VK_IMAGE_VIEW_TYPE_3D: ok = v->type == VK_IMAGE_TYPE_3D; ly0 = 0, nly = 1; break;
    case VK_IMAGE_VIEW_TYPE_CUBE: ok = v->cube && nly >= 6; nly = 6; break;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: ok = v->cube && nly >= 6 && g.feat.imageCubeArray; nly -= nly % 6; break;
    default: ok = v->type == VK_IMAGE_TYPE_2D; break;
    }
    if (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_2D) nly = 1;
    if (((type & 0x200) != 0) != (v->samples > 1)) ok = 0;
    if (!ok) {
        static int n;
        if (n++ < 8)
            rt_log("vk: texture %u (target %d, %ux%u, %u layers) does not fit a shader view of type %#x: a dummy is bound",
                   id, v->target, v->w, v->h, layers, type);
        return VK_NULL_HANDLE;
    }
    VkImageAspectFlags asp = v->aspect;
    if (asp == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        asp = w && w->set_dsmode && w->dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    VkComponentMapping cm = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                             VK_COMPONENT_SWIZZLE_IDENTITY};
    if (!storage && asp == VK_IMAGE_ASPECT_COLOR_BIT) {
        int sel[4] = {NVN_TEXTURE_SWIZZLE_R, NVN_TEXTURE_SWIZZLE_G, NVN_TEXTURE_SWIZZLE_B, NVN_TEXTURE_SWIZZLE_A};
        const nvn_texdesc *d = &r->t.d;
        if (w && w->set_swizzle) for (int i = 0; i < 4; i++) sel[i] = w->swz[i];
        else if (d->swizzle_r | d->swizzle_g | d->swizzle_b | d->swizzle_a)   // the builder's (SetDefaults: identity)
            sel[0] = d->swizzle_r, sel[1] = d->swizzle_g, sel[2] = d->swizzle_b, sel[3] = d->swizzle_a;
        cm = (VkComponentMapping){swz_of(sel[0], &v->tf), swz_of(sel[1], &v->tf), swz_of(sel[2], &v->tf), swz_of(sel[3], &v->tf)};
    }
    if (w && w->set_format && w->format != v->fmt) LOG_ONCE("vk: a texture view with another format (%#x on %#x) reads the image's format", w->format, v->fmt);
    return tex_sview(v, vt, asp, lv0, nlv, ly0, nly, cm);
}

static VkImageView reg_view(uint32_t id, uint32_t type, int storage) {
    if (dg_rec || id >= g_ntreg) return reg_view_uncached(id, type, storage);
    RegView *q = &g_rview[id];
    uint32_t key = type << 1 | (storage != 0);
    if (q->v && q->epoch == (uint32_t)view_epoch && q->key == key) {
        ff_perf.view_hits++;
        if (q->seen != (uint32_t)st.presents) {   // (once a frame is enough for tex_trim)
            q->seen = (uint32_t)st.presents;
            if (g_treg[id].vt) g_treg[id].vt->last_use = st.presents;
        }
        return q->v;
    }
    TexReg *r = &g_treg[id];
    VkImageView v = reg_view_uncached(id, type, storage);
    if (v) {
        *q = (RegView){v, (uint32_t)view_epoch, key, (uint32_t)st.presents - 1};
        r->vt = *tex_slot((uintptr_t)r->t.mem, &r->t.d);
        r->type = type;
        r->storage = storage;
        r->epoch = view_epoch;
        r->cached = v;
    }
    return v;
}

// ---- texel buffers (buffer textures and images): a buffer view per use, on placed storage in place or on a staged
// copy of it
static VkBufferView *g_bviews;
static int g_nbv, g_capbv;

// The driver's objects for them come from a block that is empty again after each run: about 900 a frame, each a
// malloc and a free of the kit's locked, checked heap otherwise. What does not fit goes to the heap.
static _Alignas(64) uint8_t g_bv_mem[256u << 10];
static size_t g_bv_used;
static VKAPI_ATTR void *VKAPI_CALL bv_alloc(void *u, size_t n, size_t align, VkSystemAllocationScope scope) {
    (void)u, (void)scope;
    if (align < 16) align = 16;
    size_t at = (g_bv_used + align - 1) & ~(align - 1);
    if (align <= 64 && at <= sizeof g_bv_mem && n <= sizeof g_bv_mem - at) {
        g_bv_used = at + n;
        return g_bv_mem + at;
    }
    void *p = NULL;
    return posix_memalign(&p, align, n ? n : 1) ? NULL : p;
}
static VKAPI_ATTR void VKAPI_CALL bv_free(void *u, void *p) {
    (void)u;
    if (p && !((uint8_t *)p >= g_bv_mem && (uint8_t *)p < g_bv_mem + sizeof g_bv_mem)) free(p);
}
static VKAPI_ATTR void *VKAPI_CALL bv_realloc(void *u, void *p, size_t n, size_t align, VkSystemAllocationScope scope) {
    (void)u, (void)p, (void)n, (void)align, (void)scope;
    return NULL;   // (no driver resizes a view; NULL is an allocation failure to it)
}
static const VkAllocationCallbacks g_bv_cb = {NULL, bv_alloc, bv_realloc, bv_free, NULL, NULL};

static VkBufferView bview_new(const VkBufferViewCreateInfo *ci) {   // lives until the run's end; VK_NULL_HANDLE: failed
    VkBufferView v;
    if (vkCreateBufferView(g.dev, ci, &g_bv_cb, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (g_nbv == g_capbv) g_bviews = realloc(g_bviews, sizeof *g_bviews * (size_t)(g_capbv = g_capbv ? g_capbv * 2 : 64));
    g_bviews[g_nbv++] = v;
    return v;
}

static void bviews_release(void) {   // after the submission is done (cb_flush)
    for (int i = 0; i < g_nbv; i++) vkDestroyBufferView(g.dev, g_bviews[i], &g_bv_cb);
    g_nbv = 0;
    g_bv_used = 0;
}

// FF (replay speed): texel views of the same staging or placed range in one run are the same view (gfx_texel_reuse,
// default on, with the staging reuse of read-only buffer textures below). UE binds its large buffer textures (scene
// and instance data) to most draws: each used to be copied and get a new VkBufferView per draw.
typedef struct { VkBuffer b; uint64_t off, n, gen; VkFormat f; VkBufferView v; } BvMemo;
static BvMemo g_bvm[1024];
static uint64_t g_bvm_hits, g_texel_reused, g_bv_made;
static int texel_reuse_on(void) {
    static int v = -1;
    if (v < 0) v = ff_cfg_on("gfx_texel_reuse", 1);
    return v;
}

// The ranges of 1 MiB and more that are staged again and again, for the "mem:" line: in the 01.16 console session some
// range grew from 2 to 12 MiB a frame while the game stood still, and with it the replay thread's time.
static struct { uint64_t a, n, bytes; const char *what; } g_big[32];
static void big_note(uint64_t a, uint64_t n, const char *what) {
    int free_at = -1, least = 0;
    for (int i = 0; i < 32; i++) {
        if (g_big[i].a == a && g_big[i].what == what) { g_big[i].n = n, g_big[i].bytes += n; return; }
        if (!g_big[i].a && free_at < 0) free_at = i;
        if (g_big[i].bytes < g_big[least].bytes) least = i;
    }
    if (free_at < 0) free_at = least;
    g_big[free_at].a = a, g_big[free_at].n = n, g_big[free_at].bytes = n, g_big[free_at].what = what;
}
void vk_big_text(char *buf, size_t n) {   // (the stats thread, without the lock: a snapshot) the four largest, then anew
    size_t l = 0;
    buf[0] = 0;
    for (int k = 0; k < 4; k++) {
        int m = 0;
        for (int i = 1; i < 32; i++) if (g_big[i].bytes > g_big[m].bytes) m = i;
        if (!g_big[m].bytes || l + 80 > n) break;
        l += (size_t)snprintf(buf + l, n - l, "%s%s %#llx %.1f MiB: %.0f MiB", k ? ", " : "", g_big[m].what,
                              (unsigned long long)g_big[m].a, g_big[m].n / 1048576.0, g_big[m].bytes / 1048576.0);
        g_big[m].bytes = 0;
    }
    for (int i = 0; i < 32; i++) g_big[i].bytes = 0;
}

static VkBufferView texel_view(uint32_t id, int written, int *flush, int *direct_write) {
    TexelView *q = !written && !dg_rec && id < g_ntreg ? &g_tview[id] : NULL;
    if (q && q->v && q->gen == g_arena_gen && q->rev == g_sr_rev) {
        g_texel_reused++, g_bvm_hits++;
        ff_perf.reused_bytes += q->n;
        return q->v;
    }
    int again = 0;   // the bytes were staged before: the entry is in the reuse table (a full table takes none)
    TexelView *what = id < g_ntreg ? &g_tview[id] : NULL;
    if (!what) return VK_NULL_HANDLE;
    if (!what->el) {
        const TexReg *r = tex_reg(id);
        if (!r || r->t.d.target != NVN_TEXTURE_TARGET_BUFFER) return VK_NULL_HANDLE;
        TexVkFormat tf;
        if (!tex_vk_format(r->t.d.format, &tf)) return VK_NULL_HANDLE;
        int bw, bh, bpb = nvn_fmt_bpb(r->t.d.format, &bw, &bh);
        uint64_t n = (uint64_t)r->t.d.width * (uint64_t)(bpb ? bpb : 4);
        if (!n || n >> 32 || n / (bpb ? bpb : 4) > g.props.limits.maxTexelBufferElements) return VK_NULL_HANDLE;
        what->addr = (uintptr_t)r->t.mem, what->n = (uint32_t)n, what->f = tf.vk;
        what->el = (uint32_t)(bpb ? bpb : 4);
    }
    uint64_t n = what->n, addr = what->addr;
    VkFormat vkf = what->f;
    if (!guest_src(addr, n)) return VK_NULL_HANDLE;
    if (written) skip_clear(addr, n);
    VkBuffer b;
    uint64_t off;
    uint8_t *p = NULL;
    uint64_t talign = g.props.limits.minTexelBufferOffsetAlignment ? g.props.limits.minTexelBufferOffsetAlignment : 1;
    if (placed_buf(addr, n, &b, &off) && off % talign == 0) {
        rs_add(written ? &g_hw : &g_hr, addr, n);
        if (written) *direct_write = 1;
        g_pl_direct++;
    } else if (fwd_find(addr, n, talign, &b, &off, &p)) {
    } else if (!written && texel_reuse_on() && sr_find(addr, n, talign, &b, &off)) {
        g_texel_reused++;   // (staged before in this run and not written since)
        again = 1;
    } else {
        const uint8_t *src = cpu_src(addr, n);
        p = stage_try(n, talign, &b, &off);
        if (!p) return VK_NULL_HANDLE;
        if (n >= (1u << 20)) big_note(addr, n, written ? "written buffer texture" : "buffer texture");
        cj_copy(p, src, n);
        if (placed_left(addr)) g_pl_staged++;
        if (!written && texel_reuse_on()) sr_add(addr, n, b, off);
    }
    BvMemo *m = NULL;
    if (!written && texel_reuse_on()) {
        uint64_t h = ((uint64_t)(uintptr_t)b ^ off * 0x9E3779B97F4A7C15ull ^ n * 0xff51afd7ed558ccdull ^ (uint64_t)vkf) *
                     0xc4ceb9fe1a85ec53ull;
        m = &g_bvm[(h >> 40) & 1023];
        if (m->gen == g_arena_gen && m->b == b && m->off == off && m->n == n && m->f == vkf) {
            g_bvm_hits++;
            if (q && again) q->v = m->v, q->gen = g_arena_gen, q->rev = g_sr_rev;
            return m->v;
        }
    }
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, b, vkf, off, n};
    VkBufferView bv = bview_new(&ci);
    if (!bv) return VK_NULL_HANDLE;
    g_bv_made++;
    if (m) *m = (BvMemo){b, off, n, g_arena_gen, vkf, bv};
    if (written && p) {
        readback_guest((Readback){(uint8_t *)(uintptr_t)addr, p, 1, n, n, n, 0});
        *flush = 1;
    }
    return bv;
}

// ---- SPIR-V rewrites, after TotK vk_pipeline.c spirv_rebind / spirv_add_outputs / spirv_fixup (same jobs; FF's
// versions are written for this back end's single-module pipelines)
enum { SPV_OP_ENTRY_POINT = 15, SPV_OP_TYPE_INT = 21, SPV_OP_TYPE_FLOAT = 22, SPV_OP_TYPE_VECTOR = 23,
       SPV_OP_TYPE_POINTER = 32, SPV_OP_CONSTANT = 43, SPV_OP_CONSTANT_COMPOSITE = 44, SPV_OP_CONSTANT_NULL = 46,
       SPV_OP_FUNCTION = 54, SPV_OP_VARIABLE = 59, SPV_OP_DECORATE = 71, SPV_DEC_BUILTIN = 11, SPV_DEC_LOCATION = 30,
       SPV_DEC_BINDING = 33, SPV_SC_OUTPUT = 3 };

static uint32_t *spirv_rebind(const uint32_t *w, uint64_t n, uint32_t off) {
    uint32_t *o = malloc(n * 4);
    if (!o) return NULL;
    memcpy(o, w, n * 4);
    for (uint64_t i = 5; i < n;) {
        uint32_t op = o[i] & 0xffff, len = o[i] >> 16;
        if (!len || i + len > n) break;
        if (op == SPV_OP_DECORATE && len >= 4 && o[i + 2] == SPV_DEC_BINDING && o[i + 3] >= 1) o[i + 3] += off;
        i += len;
    }
    return o;
}

static uint32_t *spirv_add_outputs(const uint32_t *w, uint64_t n, uint32_t missing, const GfxShaderIo io[32],
                                   uint64_t *out_n) {
    uint64_t ep_at = 0, ann_end = 0, fn_at = 0;
    uint32_t bound = w[3], scalar[3] = {0, 0, 0};
    struct { uint32_t id, comp, count; } vec[64];
    struct { uint32_t id, type; } ptr[64];
    int nvec = 0, nptr = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return NULL;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_ENTRY_POINT && !ep_at) ep_at = i;
        else if (op == SPV_OP_DECORATE || op == 72 || op == 73 || op == 74 || op == 75 || op == 332 || op == 5632 || op == 5633)
            ann_end = i + len;
        else if (op == SPV_OP_TYPE_FLOAT && len >= 3 && a[1] == 32) scalar[GFX_TYPE_FLOAT] = a[0];
        else if (op == SPV_OP_TYPE_INT && len >= 4 && a[1] == 32) scalar[a[2] ? GFX_TYPE_SINT : GFX_TYPE_UINT] = a[0];
        else if (op == SPV_OP_TYPE_VECTOR && len >= 4 && nvec < 64) vec[nvec].id = a[0], vec[nvec].comp = a[1], vec[nvec++].count = a[2];
        else if (op == SPV_OP_TYPE_POINTER && len >= 4 && a[1] == SPV_SC_OUTPUT && nptr < 64) ptr[nptr].id = a[0], ptr[nptr++].type = a[2];
        else if (op == SPV_OP_FUNCTION) { fn_at = i; break; }
        i += len;
    }
    if (!ep_at || !ann_end || !fn_at || ann_end < ep_at || fn_at < ann_end) return NULL;
    uint32_t types[32 * 40], decs[32 * 4], vars[32], zero[3] = {0, 0, 0}, one[3] = {0, 0, 0};
    int nt = 0, nd = 0, nv = 0;
    for (int l = 0; l < 32; l++) {
        if (!(missing >> l & 1)) continue;
        int t = io[l].type <= GFX_TYPE_UINT ? io[l].type : GFX_TYPE_FLOAT;
        uint32_t comps = io[l].comps ? io[l].comps : 4;
        if (!scalar[t]) {
            scalar[t] = bound++;
            if (t == GFX_TYPE_FLOAT) types[nt++] = 3u << 16 | SPV_OP_TYPE_FLOAT, types[nt++] = scalar[t], types[nt++] = 32;
            else types[nt++] = 4u << 16 | SPV_OP_TYPE_INT, types[nt++] = scalar[t], types[nt++] = 32, types[nt++] = t == GFX_TYPE_SINT;
        }
        uint32_t type = scalar[t];
        if (comps > 1) {
            int k = 0;
            while (k < nvec && !(vec[k].comp == type && vec[k].count == comps)) k++;
            if (k == nvec) {
                if (nvec == 64) return NULL;
                vec[nvec].id = bound++, vec[nvec].comp = type, vec[nvec++].count = comps;
                types[nt++] = 4u << 16 | SPV_OP_TYPE_VECTOR, types[nt++] = vec[k].id, types[nt++] = type, types[nt++] = comps;
            }
            type = vec[k].id;
        }
        int k = 0;
        while (k < nptr && ptr[k].type != type) k++;
        if (k == nptr) {
            if (nptr == 64) return NULL;
            ptr[nptr].id = bound++, ptr[nptr++].type = type;
            types[nt++] = 4u << 16 | SPV_OP_TYPE_POINTER, types[nt++] = ptr[k].id, types[nt++] = SPV_SC_OUTPUT, types[nt++] = type;
        }
        uint32_t init = bound++, var = bound++;
        if (comps == 4) {
            if (!zero[t]) {
                zero[t] = bound++, one[t] = bound++;
                types[nt++] = 4u << 16 | SPV_OP_CONSTANT, types[nt++] = scalar[t], types[nt++] = zero[t], types[nt++] = 0;
                types[nt++] = 4u << 16 | SPV_OP_CONSTANT, types[nt++] = scalar[t], types[nt++] = one[t],
                types[nt++] = t == GFX_TYPE_FLOAT ? 0x3f800000 : 1;
            }
            types[nt++] = 7u << 16 | SPV_OP_CONSTANT_COMPOSITE, types[nt++] = type, types[nt++] = init;
            types[nt++] = zero[t], types[nt++] = zero[t], types[nt++] = zero[t], types[nt++] = one[t];
        } else {
            types[nt++] = 3u << 16 | SPV_OP_CONSTANT_NULL, types[nt++] = type, types[nt++] = init;
        }
        types[nt++] = 5u << 16 | SPV_OP_VARIABLE, types[nt++] = ptr[k].id, types[nt++] = var, types[nt++] = SPV_SC_OUTPUT,
        types[nt++] = init;
        decs[nd++] = 4u << 16 | SPV_OP_DECORATE, decs[nd++] = var, decs[nd++] = SPV_DEC_LOCATION, decs[nd++] = (uint32_t)l;
        vars[nv++] = var;
    }
    uint64_t total = n + (uint64_t)(nt + nd + nv);
    uint32_t *o = malloc(total * 4), *p = o;
    if (!o) return NULL;
    uint32_t ep_len = w[ep_at] >> 16;
    memcpy(p, w, 5 * 4), p[3] = bound, p += 5;
    memcpy(p, w + 5, (ep_at - 5) * 4), p += ep_at - 5;
    *p++ = (ep_len + (uint32_t)nv) << 16 | SPV_OP_ENTRY_POINT;
    memcpy(p, w + ep_at + 1, (ep_len - 1) * 4), p += ep_len - 1;
    memcpy(p, vars, (size_t)nv * 4), p += nv;
    memcpy(p, w + ep_at + ep_len, (ann_end - ep_at - ep_len) * 4), p += ann_end - ep_at - ep_len;
    memcpy(p, decs, (size_t)nd * 4), p += nd;
    memcpy(p, w + ann_end, (fn_at - ann_end) * 4), p += fn_at - ann_end;
    memcpy(p, types, (size_t)nt * 4), p += nt;
    memcpy(p, w + fn_at, (n - fn_at) * 4), p += n - fn_at;
    *out_n = (uint64_t)(p - o);
    return o;
}

static uint32_t *spirv_fixup(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    enum { OP_EXTENSION = 10, OP_CAPABILITY = 17, OP_MEMBER_NAME = 6, OP_EXECUTION_MODE = 16, OP_TYPE_ARRAY = 28,
           OP_TYPE_STRUCT = 30, OP_MEMBER_DECORATE = 72, OP_ACCESS_CHAIN = 65, OP_IN_BOUNDS_ACCESS_CHAIN = 66,
           OP_BEGIN_INTERLOCK = 5364, OP_END_INTERLOCK = 5365, CAP_SAMPLE_INTERLOCK = 5363, CAP_PIXEL_INTERLOCK = 5378,
           CAP_RATE_INTERLOCK = 5372, BUILTIN_CLIP = 3, BUILTIN_CULL = 4 };
    if (n < 5) return NULL;
    uint32_t bound = w[3] < (1u << 22) ? w[3] : (1u << 22);
    uint32_t *val = calloc(bound, sizeof *val), *elem = calloc(bound, sizeof *elem), *len = calloc(bound, sizeof *len),
             *pointee = calloc(bound, sizeof *pointee), *var_type = calloc(bound, sizeof *var_type);
    uint32_t *o = NULL;
    int interlock_used = 0, interlock_declared = 0, cull_ok = 0;
    uint32_t cull_struct = 0, cull_member = 0, clip_member = ~0u, members = 0, member_types[8] = {0};
    if (!val || !elem || !len || !pointee || !var_type) goto out;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        if (!l || i + l > n) goto out;
        const uint32_t *a = w + i + 1;
        if (op == OP_BEGIN_INTERLOCK || op == OP_END_INTERLOCK) interlock_used = 1;
        else if (op == OP_EXECUTION_MODE && l >= 3 && a[1] >= 5366 && a[1] <= 5371) interlock_used = 1;
        else if (op == OP_CAPABILITY && l >= 2 && (a[0] == CAP_PIXEL_INTERLOCK || a[0] == CAP_SAMPLE_INTERLOCK || a[0] == CAP_RATE_INTERLOCK))
            interlock_declared = 1;
        else if (op == SPV_OP_CONSTANT && l == 4 && a[1] < bound) val[a[1]] = a[2];
        else if (op == OP_TYPE_ARRAY && l >= 4 && a[0] < bound) elem[a[0]] = a[1], len[a[0]] = a[2] < bound ? val[a[2]] : 0;
        else if (op == SPV_OP_TYPE_POINTER && l >= 4 && a[0] < bound) pointee[a[0]] = a[2];
        else if (op == SPV_OP_VARIABLE && l >= 4 && a[1] < bound) var_type[a[1]] = a[0] < bound ? pointee[a[0]] : 0;
        else if (op == OP_MEMBER_DECORATE && l >= 5 && a[2] == SPV_DEC_BUILTIN && a[3] == BUILTIN_CULL) cull_struct = a[0], cull_member = a[1];
        else if (op == OP_MEMBER_DECORATE && l >= 5 && a[2] == SPV_DEC_BUILTIN && a[3] == BUILTIN_CLIP) clip_member = a[1];
        else if (op == OP_TYPE_STRUCT && cull_struct && a[0] == cull_struct && l >= 2) {
            members = l - 2;
            for (uint32_t m = 0; m < members && m < 8; m++) member_types[m] = a[1 + m];
        } else if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && l >= 5 && cull_struct && a[2] < bound) {
            uint32_t t = var_type[a[2]], k = 3;
            if (t < bound && t && elem[t] == cull_struct) k = 4;
            if ((t == cull_struct || k == 4) && k + 1 < l && a[k] < bound && val[a[k]] == cull_member) cull_struct = 0;
        }
        i += l;
    }
    uint32_t limit = g.props.limits.maxCombinedClipAndCullDistances;
    if (cull_struct && members && members <= 8 && cull_member == members - 1 && clip_member < members) {
        uint32_t clip_t = member_types[clip_member], cull_t = member_types[cull_member];
        uint32_t clip_n = clip_t < bound ? len[clip_t] : 0, cull_n = cull_t < bound ? len[cull_t] : 0;
        cull_ok = clip_n + cull_n > limit && clip_n <= limit;
    }
    int strip = interlock_declared && !interlock_used;
    if (!strip && !cull_ok) goto out;
    o = malloc(n * 4);
    if (!o) goto out;
    uint64_t on = 5;
    memcpy(o, w, 5 * 4);
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        int drop = 0;
        if (strip && op == OP_CAPABILITY && (a[0] == CAP_PIXEL_INTERLOCK || a[0] == CAP_SAMPLE_INTERLOCK || a[0] == CAP_RATE_INTERLOCK)) drop = 1;
        if (strip && op == OP_EXTENSION && l >= 2 && !strncmp((const char *)a, "SPV_EXT_fragment_shader_interlock", (l - 1) * 4)) drop = 1;
        if (cull_ok && (op == OP_MEMBER_DECORATE || op == OP_MEMBER_NAME) && l >= 3 && a[0] == cull_struct && a[1] == cull_member) drop = 1;
        if (!drop) {
            memcpy(o + on, w + i, l * 4);
            if (cull_ok && op == OP_TYPE_STRUCT && a[0] == cull_struct) o[on] = (l - 1) << 16 | op;
            on += op == OP_TYPE_STRUCT && cull_ok && a[0] == cull_struct ? l - 1 : l;
        }
        i += l;
    }
    *out_n = on;
out:
    free(val), free(elem), free(len), free(pointee), free(var_type);
    return o;
}

// A layered draw's vertex stage (its geometry stage is not run): gl_Layer = gl_InstanceIndex - gl_BaseInstance, which is
// what UE's volume-slice geometry stages pass on (the vertex stage's instance id, its LayerIndex output; MinZ is 0 for
// the volumes seen). Stores before each OpReturn of the entry function. NULL when the shader does not read the
// instance index (nothing to take the layer from) or the module is not one this understands.
static uint64_t g_layer_vs;
static uint32_t *spirv_add_layer(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    enum { OP_CAPABILITY = 17, OP_EXTENSION = 10, OP_LOAD = 61, OP_STORE = 62, OP_ISUB = 130, OP_RETURN = 253,
           OP_FUNCTION_END = 56, CAP_LAYER_EXT = 5254, BI_LAYER = 9, BI_INSTANCE_INDEX = 43, BI_BASE_INSTANCE = 4425 };
    if (n < 6) return NULL;
    uint32_t bound = w[3], ep_fn = 0, inst = 0, base = 0, inst_ptr = 0, base_ptr = 0, int_t = 0, out_ptr = 0;
    uint64_t ep_at = 0, ann_end = 0, fn_at = 0, caps_end = 5;
    int has_cap = 0, has_ext = 0;
    for (uint64_t i = 5; i < n;) {   // decorations first: the builtin variables
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return NULL;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_DECORATE && len >= 4 && a[1] == SPV_DEC_BUILTIN) {
            if (a[2] == BI_INSTANCE_INDEX) inst = a[0];
            else if (a[2] == BI_BASE_INSTANCE) base = a[0];
            else if (a[2] == BI_LAYER) return NULL;   // writes the layer itself
        }
        i += len;
    }
    if (!inst) return NULL;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (op == OP_CAPABILITY) { caps_end = i + len; if (a[0] == CAP_LAYER_EXT) has_cap = 1; }
        else if (op == OP_EXTENSION && !strncmp((const char *)a, "SPV_EXT_shader_viewport_index_layer", (len - 1) * 4)) has_ext = 1;
        else if (op == SPV_OP_ENTRY_POINT && !ep_at) ep_at = i, ep_fn = a[1];
        else if (op == SPV_OP_DECORATE || op == 72 || op == 73 || op == 74 || op == 75 || op == 332 || op == 5632 || op == 5633)
            ann_end = i + len;
        else if (op == SPV_OP_VARIABLE && len >= 4 && a[1] == inst) inst_ptr = a[0];
        else if (op == SPV_OP_VARIABLE && len >= 4 && base && a[1] == base) base_ptr = a[0];
        else if (op == SPV_OP_FUNCTION && !fn_at) fn_at = i;
        i += len;
    }
    if (!ep_at || !ann_end || !fn_at || !inst_ptr || (base && !base_ptr)) return NULL;
    for (uint64_t i = 5; i < fn_at;) {   // the instance index's type: a 32-bit integer
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_TYPE_POINTER && len >= 4 && a[0] == inst_ptr) int_t = a[2];
        i += len;
    }
    for (uint64_t i = 5; i < fn_at && int_t;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        if (op == SPV_OP_TYPE_POINTER && len >= 4 && a[1] == SPV_SC_OUTPUT && a[2] == int_t) out_ptr = a[0];
        i += len;
    }
    if (!int_t) return NULL;
    uint32_t returns = 0;
    int in_ep = 0;
    for (uint64_t i = fn_at; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == SPV_OP_FUNCTION) in_ep = w[i + 2] == ep_fn;
        else if (op == OP_FUNCTION_END) in_ep = 0;
        else if (op == OP_RETURN && in_ep) returns++;
        i += len;
    }
    if (!returns) return NULL;
    uint32_t *o = malloc((n + 64 + (uint64_t)returns * 16) * 4), *p = o;
    if (!o) return NULL;
    uint32_t var = bound++, ptr = out_ptr ? out_ptr : bound++;
    memcpy(p, w, 5 * 4), p += 5;
    memcpy(p, w + 5, (caps_end - 5) * 4), p += caps_end - 5;
    if (!has_cap) *p++ = 2u << 16 | OP_CAPABILITY, *p++ = CAP_LAYER_EXT;
    if (!has_ext) {
        static const char ext[] = "SPV_EXT_shader_viewport_index_layer";   // 35 characters + NUL: 9 words
        uint32_t words[9] = {0};
        memcpy(words, ext, sizeof ext);
        *p++ = 10u << 16 | OP_EXTENSION;
        memcpy(p, words, sizeof words), p += 9;
    }
    memcpy(p, w + caps_end, (ep_at - caps_end) * 4), p += ep_at - caps_end;
    uint32_t ep_len = w[ep_at] >> 16;
    *p++ = (ep_len + 1) << 16 | SPV_OP_ENTRY_POINT;
    memcpy(p, w + ep_at + 1, (ep_len - 1) * 4), p += ep_len - 1;
    *p++ = var;
    memcpy(p, w + ep_at + ep_len, (ann_end - ep_at - ep_len) * 4), p += ann_end - ep_at - ep_len;
    *p++ = 4u << 16 | SPV_OP_DECORATE, *p++ = var, *p++ = SPV_DEC_BUILTIN, *p++ = BI_LAYER;
    memcpy(p, w + ann_end, (fn_at - ann_end) * 4), p += fn_at - ann_end;
    if (!out_ptr) *p++ = 4u << 16 | SPV_OP_TYPE_POINTER, *p++ = ptr, *p++ = SPV_SC_OUTPUT, *p++ = int_t;
    *p++ = 4u << 16 | SPV_OP_VARIABLE, *p++ = ptr, *p++ = var, *p++ = SPV_SC_OUTPUT;
    in_ep = 0;
    for (uint64_t i = fn_at; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == SPV_OP_FUNCTION) in_ep = w[i + 2] == ep_fn;
        else if (op == OP_FUNCTION_END) in_ep = 0;
        else if (op == OP_RETURN && in_ep) {
            uint32_t t1 = bound++, val = t1;
            *p++ = 4u << 16 | OP_LOAD, *p++ = int_t, *p++ = t1, *p++ = inst;
            if (base) {
                uint32_t t2 = bound++;
                val = bound++;
                *p++ = 4u << 16 | OP_LOAD, *p++ = int_t, *p++ = t2, *p++ = base;
                *p++ = 5u << 16 | OP_ISUB, *p++ = int_t, *p++ = val, *p++ = t1, *p++ = t2;
            }
            *p++ = 3u << 16 | OP_STORE, *p++ = var, *p++ = val;
        }
        memcpy(p, w + i, len * 4), p += len;
        i += len;
    }
    o[3] = bound;
    *out_n = (uint64_t)(p - o);
    return o;
}

// A module of shader s: kind 0 as translated, 1 a vertex shader with outputs added for `arg` (a Location mask; io
// their types), 2 a fragment shader with its bindings moved by `arg`, 3 kind 1 writing the layer (spirv_add_layer).
// Made for one pipeline by the thread that makes it and destroyed after it (pipe_build): the driver reads a module only
// while it compiles, and 700 of them kept 40 MiB of the PS4's heap.
static uint64_t g_modules, g_module_fail;

#include "pipe_ahead.h"
#include "batch_depth.h"
static VkShaderModule module_for(const GfxShader *s, int kind, uint32_t arg, const GfxShaderIo *io) {
    uint64_t words;
    const uint32_t *w = gfx_shader_spirv(s, &words);
    uint32_t *tmp = NULL, *tmp2 = NULL;
    uint64_t n2 = words;
    if (!w) { __atomic_add_fetch(&g_module_fail, 1, __ATOMIC_RELAXED); return VK_NULL_HANDLE; }
    if (kind == 4) {
        tmp = batch_depth_vs(w, words, &n2);
        if (!tmp) { gfx_shader_spirv_done(s); return VK_NULL_HANDLE; }
        w = tmp;
        words = n2;
    }
    if ((kind == 1 || kind == 3 || kind == 4) && arg) {
        uint32_t *added = spirv_add_outputs(w, words, arg, io, &n2);
        if (added) free(tmp), tmp = added, w = tmp, words = n2;
        else if (kind == 4) { free(tmp); gfx_shader_spirv_done(s); return VK_NULL_HANDLE; }
        else LOG_ONCE("vk: could not add vertex outputs for unwritten fragment inputs (first mask %#x)", arg);
    }
    if (kind == 3) {
        uint32_t *t3 = spirv_add_layer(w, words, &n2);
        if (t3) free(tmp), tmp = t3, w = t3, words = n2, __atomic_add_fetch(&g_layer_vs, 1, __ATOMIC_RELAXED);
        else LOG_ONCE("vk: a layered draw's vertex shader does not read the instance index: it renders the first layer only");
    } else if (kind == 2 && arg) {
        tmp = spirv_rebind(w, words, arg);
        if (tmp) w = tmp;
    }
    uint64_t fn = 0;
    tmp2 = spirv_fixup(w, words, &fn);
    if (tmp2) w = tmp2, words = fn;
    uint32_t *tmp3 = kind == 0 || kind == 2 ? dg_spirv_guard(w, words, &fn) : NULL;   // diag: NaN guard (diag_nan_guard)
    if (tmp3) w = tmp3, words = fn;
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)words * 4, w};
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(g.dev, &ci, NULL, &m);
    if (r != VK_SUCCESS) m = VK_NULL_HANDLE;
    __atomic_add_fetch(r == VK_SUCCESS ? &g_modules : &g_module_fail, 1, __ATOMIC_RELAXED);
    gfx_shader_spirv_done(s);
    free(tmp), free(tmp2), free(tmp3);
    return m;
}

// One past the highest binding a shader uses (1 with no resources: binding 0 is the support buffer).
static uint32_t binding_span(const GfxShader *s) {
    uint32_t span = 1;
    for (int k = 0; k < GFX_RES_KINDS; k++) {
        const GfxShaderRes *r;
        int n = gfx_shader_resources(s, k, &r);
        for (int i = 0; i < n; i++) {
            uint32_t e = r[i].binding + (uint32_t)(r[i].count ? r[i].count : 1);
            if (e > span) span = e;
        }
    }
    return span;
}

// ---- descriptor layouts
#define MAX_BINDINGS 96
static VkDescriptorType descriptor_type(int kind, const GfxShaderRes *r) {
    int buffer = (r->type & 0xff) == 2;
    switch (kind) {
    case GFX_RES_UBO: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case GFX_RES_SSBO: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case GFX_RES_TEX:
        if (buffer) return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        if ((r->type & 0xff) == 0) return VK_DESCRIPTOR_TYPE_SAMPLER;   // FF: a sampler-only array (pool arrays)
        return r->separate ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    default: return buffer ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    }
}

typedef struct Layout {
    struct Layout *next;
    unsigned sets, available; // 1-based chains, rewound only after cb_flush waits
    uint64_t gen;             // g_set_gen when `available` was last rewound
    uint32_t n;
    VkDescriptorSetLayoutBinding b[MAX_BINDINGS];
    VkDescriptorSetLayout sl;
    VkPipelineLayout pl;
} Layout;
static Layout *g_layouts;

// Bindings of the stages (fs may be NULL; cs alone for compute); 0 when they do not fit.
static int bindings_of(const GfxShader *a, VkShaderStageFlags abit, const GfxShader *b, uint32_t boff,
                       VkDescriptorSetLayoutBinding *out, uint32_t *n) {
    out[0] = (VkDescriptorSetLayoutBinding){0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, abit | (b ? VK_SHADER_STAGE_FRAGMENT_BIT : 0), NULL};
    *n = 1;
    const GfxShader *sh[2] = {a, b};
    for (int j = 0; j < 2; j++) {
        if (!sh[j]) continue;
        uint32_t off = j ? boff : 0;
        VkShaderStageFlags bit = j ? VK_SHADER_STAGE_FRAGMENT_BIT : abit;
        for (int k = 0; k < GFX_RES_KINDS; k++) {
            const GfxShaderRes *r;
            int cnt = gfx_shader_resources(sh[j], k, &r);
            for (int i = 0; i < cnt; i++) {
                if (*n == MAX_BINDINGS || !r[i].binding) return 0;
                out[(*n)++] = (VkDescriptorSetLayoutBinding){r[i].binding + off, descriptor_type(k, &r[i]),
                                                             r[i].count ? r[i].count : 1, bit, NULL};
            }
        }
    }
    return 1;
}

static Layout *layout_get(const VkDescriptorSetLayoutBinding *b, uint32_t n) {   // (under g_pipes_lock)
    for (Layout *l = g_layouts; l; l = l->next)
        if (l->n == n && !memcmp(l->b, b, sizeof *b * n)) return l;
    Layout *l = calloc(1, sizeof *l);
    l->n = n;
    memcpy(l->b, b, sizeof *b * n);
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, n, l->b};
    if (vkCreateDescriptorSetLayout(g.dev, &ci, NULL, &l->sl) != VK_SUCCESS) { free(l); return NULL; }
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &l->sl, 0, NULL};
    if (vkCreatePipelineLayout(g.dev, &pci, NULL, &l->pl) != VK_SUCCESS) { free(l); return NULL; }
    l->next = g_layouts;
    __atomic_store_n(&g_layouts, l, __ATOMIC_RELEASE);   // (dpools_reset walks the list without the lock)
    return l;
}

// ---- descriptor pools: sets live until the submission is done
static VkDescriptorPool g_dpools[64];
static int g_ndpools, g_dpool_cur;

static VkDescriptorPool dpool_new(void) {
    VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                 {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16384}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 8192},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 8192}};
    VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4096,
                                     (uint32_t)(sizeof ps / sizeof *ps), ps};
    VkDescriptorPool p;
    VKCHECK(vkCreateDescriptorPool(g.dev, &ci, NULL, &p));
    return p;
}

// Reuse allocations, never contents. cb_sync inside a draw intentionally does
// not rewind this list. The pending draw still owns its set across that wait.
static struct { VkDescriptorSet ds; unsigned next; } set_nodes[4097];
static unsigned set_count;
static int set_recycle = -1;
static uint64_t g_set_gen = 1;   // a layout of an older one rewinds its chain at its next use (dpools_reset)
static VkDescriptorSet dset_alloc(Layout *layout) {
    if (set_recycle < 0) set_recycle = ff_cfg_on("gfx_recycle_sets", 1);
    VkDescriptorSetLayout sl = layout->sl;
    RC.sets++;
    if (layout->gen != g_set_gen) layout->gen = g_set_gen, layout->available = layout->sets;
    unsigned id = layout->available;
    if (id) {
        layout->available = set_nodes[id].next;
        RC.recycled++;
        return set_nodes[id].ds;
    }
    for (;;) {
        if (g_dpool_cur == g_ndpools) {
            if (g_ndpools == 64) rt_fatal("vk: descriptor pools exhausted in one submission");
            g_dpools[g_ndpools++] = dpool_new();
        }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_dpools[g_dpool_cur], 1, &sl};
        VkDescriptorSet ds;
        VkResult r = vkAllocateDescriptorSets(g.dev, &ai, &ds);
        if (r == VK_SUCCESS) {
            if (set_recycle && set_count < 4096) {
                unsigned node = ++set_count;
                set_nodes[node].ds = ds;
                set_nodes[node].next = layout->sets;
                layout->sets = node;
            }
            return ds;
        }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) rt_fatal("vk: vkAllocateDescriptorSets failed: %d", (int)r);
        g_dpool_cur++;
    }
}

static void dpools_reset(void) {   // after the submission is done (cb_flush)
    ff_perf.dsets += RC.sets, ff_perf.recycled += RC.recycled, RC.sets = RC.recycled = 0;
    g_set_gen++;
    if (set_recycle == 1 && set_count < 4096 && g_dpool_cur < 2) return;
    set_count = 0;
    for (Layout *l = __atomic_load_n(&g_layouts, __ATOMIC_ACQUIRE); l; l = l->next) l->sets = l->available = 0;
    for (int i = 0; i < g_ndpools; i++) vkResetDescriptorPool(g.dev, g_dpools[i], 0);
    g_dpool_cur = 0;
}

// ---- driver banks and the support buffer
#define C0_BYTES 0x800u
#define SUPPORT_BYTES 1488u   // Ryujinx SupportBuffer (std140); FF leaves TotK's fields past point_size (1392) zero

static void c0_table(uint8_t *at, const p_bind_buf *b) {
    for (int r = 0; r < 16; r++) {
        uint64_t a = b[r].addr;
        uint32_t n = (uint32_t)b[r].size;
        memcpy(at + 16 * r, &a, 8);
        memcpy(at + 16 * r + 8, &n, 4);
    }
}

// TotK vk_c0_fill (layout from nxnative dm/gfx/nvn/nvn_mtl.m, MIT)
static void c0_fill(uint8_t *bank, int stage, const uint32_t dispatch[3], uint32_t base_instance) {
    memset(bank, 0, C0_BYTES);
    int base = stage == NVN_SHADER_STAGE_VERTEX ? 0x110 : stage == NVN_SHADER_STAGE_FRAGMENT ? 0x510
             : stage == NVN_SHADER_STAGE_COMPUTE ? 0x310 : -1;
    if (base < 0) return;
    c0_table(bank + base, S.ssbo[stage]);
    if (stage == NVN_SHADER_STAGE_COMPUTE) {
        memcpy(bank + 0x200, dispatch, 12);
        c0_table(bank + 0x210, S.ubo[stage]);
        return;
    }
    const float max_point = 2047.0f;
    memcpy(bank + 0x610, &max_point, 4);
    memcpy(bank + 0x644, &base_instance, 4);
}

// c[2] as the NVN driver lays it out for the bound handles (combined, images, separate textures and samplers)
static void c2_fill(uint8_t *bank, int stage) {
    memset(bank, 0, C0_BYTES);
    for (int i = 0; i < 32; i++) memcpy(bank + 0x20 + 8 * i, &S.tex[stage][i], 8);
    for (int i = 0; i < 9; i++) memcpy(bank + 0x120 + 8 * i, &S.img[stage][i], 8);
    for (int i = 0; i < 128; i++) memcpy(bank + 0x168 + 8 * i, &S.tex[stage][i], 8);
    for (int i = 0; i < 32 && 0x568 + 8 * i + 8 <= (int)C0_BYTES; i++) memcpy(bank + 0x568 + 8 * i, &S.samp[stage][i], 8);
}

// FF: pool arrays. A bindless access whose handle the translator cannot trace to one c[2] word (Ryujinx
// BindlessElimination.GenerateBindlessAccess: e.g. a phi whose sources are c[2] values, as UE5's GPU skin cache
// pass-through vertex factory reads its position buffer "if enabled") becomes an index into arrays standing for the
// whole texture and sampler pools: texture = arr[min(handle & 0xfffff, 31)], sampler = sarr[min(handle >> 20, 31)]
// (res cbuf 0, handle type Direct, 32 entries: tools/xlate_ff/Program.cs QueryTextureArrayLengthFromPool). Real NVN
// IDs are far above 31, so for a shader with such arrays c[2] holds small indices instead of the bound handles: the
// handle of texture / image slot i reads i + 1 (| (i + 1) << 20 for a combined one), separate sampler slot j reads
// (j + 1) << 20, and entry n of the arrays is bound to slot n - 1 (entry 0: nothing, so a null handle stays null).
// Slot 30 is the last one an index can reach.
#define POOL_N 32
static int pool_array(const GfxShaderRes *x) {
    return x->count > 1 && x->slot < 0 && x->cbuf_slot == 0 && (x->handle >> 28) == 4;
}

static void c2_fill_pool(uint8_t *bank, int stage) {
    memset(bank, 0, C0_BYTES);
    for (int i = 0; i < 128; i++) {
        uint32_t n = (uint32_t)(i + 1 < POOL_N ? i + 1 : POOL_N - 1);
        if (S.tex[stage][i]) {
            uint64_t sep = n, comb = n | n << 20;
            if (i < 32) memcpy(bank + 0x20 + 8 * i, &comb, 8);
            memcpy(bank + 0x168 + 8 * i, &sep, 8);
            if (i + 1 >= POOL_N) LOG_ONCE("vk: a pool-array shader reads texture slot %d: beyond its %d entries", i, POOL_N);
        }
        if (i < 9 && S.img[stage][i]) {
            uint64_t v = n;
            memcpy(bank + 0x120 + 8 * i, &v, 8);
        }
        if (i < 32 && S.samp[stage][i] && 0x568 + 8 * i + 8 <= (int)C0_BYTES) {
            uint64_t v = (uint64_t)n << 20;
            memcpy(bank + 0x568 + 8 * i, &v, 8);
        }
    }
}

// The sampler of pool sampler entry n (slot n - 1): a separate sampler bound there, else the combined handle's.
static uint32_t pool_sampler_id(int st, uint32_t n) {
    if (!n || n > 32) return 0;
    uint64_t s = S.samp[st][n - 1];
    return (uint32_t)((s ? s : S.tex[st][n - 1]) >> 20 & 0xfff);
}

// TotK support_fill without the PCSS, shadow and HDR fields
static void support_fill(uint8_t *b, float w, float h, float point_size) {
    memset(b, 0, SUPPORT_BYTES);
    float inv[4] = {w > 0 ? 2.0f / w : 0, h > 0 ? 2.0f / h : 0, 0, 0}, size[4] = {w, h, 0, 0};
    memcpy(b + 144, inv, 16);
    memcpy(b + 160, size, 16);
    memcpy(b + 1392, &point_size, 4);   // translator patch 0008: vertex shaders that write no point size output it
    const float one = 1.0f;
    for (int i = 0; i < 73; i++) memcpy(b + 192 + 16 * i, &one, 4);   // render scale 1
}

// ---- resource binding
// FF (replay speed): a draw's descriptor writes as the numbers the set is looked up by and made from (rc_run_set): per
// binding a word binding << 32 | count << 8 | descriptor type, then each entry: buffer, offset, range (as in a
// VkDescriptorBufferInfo), sampler, view (images, all in the general layout), or a buffer view.
#define MAX_IMAGES (MAX_BINDINGS * 4 + 256)
#define MAX_TEXELS (MAX_BINDINGS * 2 + 128)
#define DSIG_CAP (4 * MAX_BINDINGS + 2 * MAX_IMAGES + MAX_TEXELS)
typedef struct {
    uint64_t sig[DSIG_CAP];
    int n, nw;          // words, bindings
    int nii, nbv, flush, bad;   // nii, nbv: images and buffer views so far
    uint32_t missing_fs;
    int direct_write;   // a storage buffer or texel buffer the shaders write is placed memory, bound in place
    uint32_t dispatch[3], base_instance;
    VkBuffer ind_buf;   // an indirect dispatch's counts in placed memory: copied into c0 on the GPU
    uint64_t ind_off;
    int pool_c2;        // FF: the shader being bound has pool arrays: its c[2] holds pool indices (c2_fill_pool)
    int npool;          // pool arrays bound (pass dump)
    uint32_t tv_id[16]; // texel views made for this draw, by texture ID (a pool array repeats the slots' views)
    VkBufferView tv[16];
    int ntv;
} Binds;
// FF (replay speed): one Binds for every draw and dispatch (the replay runs one at a time, under g_lock), its counts
// cleared; it used to be a 28 KiB calloc per draw.
static Binds g_binds;
static Binds *binds_begin(void) {
    Binds *B = &g_binds;
    B->n = B->nw = B->nii = B->nbv = B->flush = B->bad = B->direct_write = B->pool_c2 = B->npool = B->ntv = 0;
    B->missing_fs = B->base_instance = B->dispatch[0] = B->dispatch[1] = B->dispatch[2] = 0;
    B->ind_buf = VK_NULL_HANDLE, B->ind_off = 0;   // (tv_id, tv: only up to ntv)
    return B;
}
static uint64_t *binds_add(Binds *B, uint32_t binding, VkDescriptorType t, uint32_t count) {   // where its entries go
    if (B->nw == MAX_BINDINGS) rt_fatal("vk: more than %d bindings", MAX_BINDINGS);   // (bindings_of made the layout: no)
    B->nw++;
    B->sig[B->n++] = (uint64_t)binding << 32 | (uint64_t)count << 8 | (uint64_t)t;
    return &B->sig[B->n];
}
static void binds_buffer(Binds *B, uint32_t binding, VkDescriptorType t, VkDescriptorBufferInfo b) {
    uint64_t *to = binds_add(B, binding, t, 1);
    to[0] = (uint64_t)(uintptr_t)b.buffer, to[1] = b.offset, to[2] = b.range;
    B->n += 3;
}

// FF (replay speed): the driver banks (c0, c2) and the support buffer are mostly the same bytes from one draw to the
// next. Each is staged once per arena run and later draws with the same bytes bind that copy (gfx_bank_reuse, default
// on): less staging, and descriptor sets that can be the same as the draw before's (dset_bind).
enum { BANK_SUPPORT, BANK_C0 = 1, BANK_C2 = 4, BANK_N = 7 };   // c0 / c2 + 0 vertex, 1 fragment, 2 compute
static struct { uint64_t gen; VkBuffer b; uint64_t off; uint32_t n; uint8_t bytes[C0_BYTES]; } g_bank[BANK_N];
static uint64_t g_bank_hits, g_bank_misses;
static int bank_reuse_on(void) {
    static int v = -1;
    if (v < 0) v = ff_cfg_on("gfx_bank_reuse", 1);
    return v;
}
static VkDescriptorBufferInfo bank_stage(int id, const uint8_t *bytes, uint32_t n, uint64_t align) {
    int memo = id >= 0 && id < BANK_N && n <= C0_BYTES && bank_reuse_on();
    if (memo) {
        if (g_bank[id].gen == g_arena_gen && g_bank[id].n == n && !memcmp(g_bank[id].bytes, bytes, n)) {
            g_bank_hits++;
            return (VkDescriptorBufferInfo){g_bank[id].b, g_bank[id].off, n};
        }
        g_bank_misses++;
    }
    VkDescriptorBufferInfo r = {VK_NULL_HANDLE, 0, n};
    memcpy(stage_al(n, align, &r.buffer, &r.offset), bytes, n);
    if (memo) {
        g_bank[id].gen = g_arena_gen, g_bank[id].b = r.buffer, g_bank[id].off = r.offset, g_bank[id].n = n;
        memcpy(g_bank[id].bytes, bytes, n);
    }
    return r;
}

// Avoid rebuilding unchanged support and constant banks. Keys describe the inputs
// of support_fill, c0_fill and c2_fill. Indirect dispatches still use their own copy.
static uint64_t c0_revision[6], c2_revision[6];
typedef struct { uint64_t revision; uint32_t args[4]; } BankInputs;
static BankInputs bank_inputs[BANK_N];
static int same_bank(int id, BankInputs key, VkDescriptorBufferInfo *out) {
    if (!bank_reuse_on()) return 0;
    if (g_bank[id].gen == g_arena_gen && !memcmp(&bank_inputs[id], &key, sizeof key)) {
        *out = (VkDescriptorBufferInfo){g_bank[id].b, g_bank[id].off, g_bank[id].n};
        g_bank_hits++;
        ff_perf.bank_fast++;
        return 1;
    }
    bank_inputs[id] = key;
    return 0;
}
static VkDescriptorBufferInfo support_bank(float w, float h, float point) {
    BankInputs key = {0};
    memcpy(key.args, &w, 4);
    memcpy(key.args+1, &h, 4);
    memcpy(key.args+2, &point, 4);
    VkDescriptorBufferInfo out;
    if (same_bank(BANK_SUPPORT, key, &out)) return out;
    _Alignas(16) uint8_t sup[SUPPORT_BYTES];
    support_fill(sup, w, h, point);
    return bank_stage(BANK_SUPPORT, sup, SUPPORT_BYTES, g.props.limits.minUniformBufferOffsetAlignment);
}

// FF (replay speed): a draw's or dispatch's descriptor set. When its writes are the same as those of an earlier set
// of the same layout in this arena run (the same buffers, ranges, views and samplers), that set is used again:
// no vkAllocateDescriptorSets / vkUpdateDescriptorSets, and with gfx_cmd_state no rebinding (gfx_dset_reuse,
// default on). The writes come in with dstSet unset.
typedef struct { VkDescriptorSetLayout sl; uint64_t gen, h; VkDescriptorSet ds; int n; uint64_t sig[DSIG_CAP]; } DSig;
// Keep multiple signatures per layout, with exact comparisons even on hash collisions.
static DSig g_dsig[64];
static int dset_reuse_on(void) {
    static int v = -1;
    if (v < 0) v = ff_cfg_on("gfx_dset_reuse", 1);
    return v;
}
// The set of a packet's writes: found or allocated and filled, and bound, by whoever records the commands (vk_record.h).
_Static_assert(sizeof(VkDescriptorBufferInfo) == 24 && sizeof(VkBufferView) == 8, "the words of a write");
typedef struct { RcHdr h; Layout *l; uint64_t gen; int nw, n; VkPipelineBindPoint at; int force; uint64_t sig[]; } RcSet;
static void set_bind(VkDescriptorSet ds, const Layout *l, VkPipelineBindPoint at, int force) {
    if (at == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        if (!force && RC.ds == ds && RC.pl == l->pl) return;
        RC.ds = ds, RC.pl = l->pl;
    }
    vkCmdBindDescriptorSets(RC.cb, at, l->pl, 0, 1, &ds, 0, NULL);
}
static void rc_run_set(const void *pkt) {
    const RcSet *p = pkt;
    Layout *l = p->l;
    int n = p->n;
    DSig *d = NULL;
    uint64_t h = 0;
    if (dset_reuse_on()) {
        h = hash_table(p->sig, (size_t)n * 8) ^ ((uintptr_t)l->sl >> 5);
        d = &g_dsig[h & 63];
        if (d->sl == l->sl && d->gen == p->gen && d->h == h && d->n == n && !memcmp(d->sig, p->sig, (size_t)n * 8)) {
            RC.set_hits++;
            set_bind(d->ds, l, p->at, p->force);
            return;
        }
        RC.set_misses++;
    }
    VkDescriptorSet ds = dset_alloc(l);
    static VkWriteDescriptorSet w[MAX_BINDINGS];
    static VkDescriptorImageInfo ii[MAX_IMAGES];
    int i = 0, nii = 0;
    for (int k = 0; k < p->nw; k++) {
        uint64_t head = p->sig[i++];
        uint32_t c = (uint32_t)(head >> 8 & 0xffffff);
        VkDescriptorType t = (VkDescriptorType)(head & 0xff);
        const uint64_t *at = &p->sig[i];
        w[k] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, (uint32_t)(head >> 32), 0, c, t, NULL, NULL, NULL};
        if (t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            w[k].pBufferInfo = (const VkDescriptorBufferInfo *)at;
            i += 3 * (int)c;
        } else if (t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            w[k].pTexelBufferView = (const VkBufferView *)at;
            i += (int)c;
        } else {
            w[k].pImageInfo = &ii[nii];
            for (uint32_t e = 0; e < c; e++)
                ii[nii++] = (VkDescriptorImageInfo){(VkSampler)(uintptr_t)at[2 * e], (VkImageView)(uintptr_t)at[2 * e + 1], VK_IMAGE_LAYOUT_GENERAL};
            i += 2 * (int)c;
        }
    }
    vkUpdateDescriptorSets(g.dev, (uint32_t)p->nw, w, 0, NULL);
    if (d) {
        d->sl = l->sl;
        d->gen = p->gen, d->h = h, d->ds = ds, d->n = n;
        memcpy(d->sig, p->sig, (size_t)n * 8);
    }
    set_bind(ds, l, p->at, p->force);
}
// Binds the writes of B as descriptor set 0. force: the command buffer may have lost the last one's binding.
static void dset_bind(Layout *l, const Binds *B, VkPipelineBindPoint at, int force) {
    static uint64_t own[sizeof(RcSet) / 8 + DSIG_CAP];
    RcSet *p = RC.on > 0 ? rc_new(rc_run_set, sizeof *p + 8 * (uint64_t)B->n) : (RcSet *)own;
    p->l = l, p->gen = g_arena_gen, p->nw = B->nw, p->n = B->n, p->at = at, p->force = force;
    memcpy(p->sig, B->sig, 8 * (size_t)B->n);
    if (RC.on > 0) rc_done(p);
    else rc_run_set(p);
}

// A uniform or storage buffer binding: placed memory in place when `direct` (storage buffers; uniform buffers are
// snapshots: NVN's later CPU updates must not reach earlier draws), else a staged snapshot of the guest bytes.
static VkDescriptorBufferInfo buf_copy(uint64_t addr, uint64_t size, uint64_t max, uint64_t align, int written, int direct,
                                       Binds *B) {
    static VkBuffer zb;
    static uint64_t zoff;
    static uint64_t zero_gen = ~0ull;
    if (size > max) size = max;
    if (written) skip_clear(addr, size);
    if (direct && addr && size) {
        VkBuffer pb;
        uint64_t poff;
        if (placed_buf(addr, size, &pb, &poff) && poff % (align ? align : 1) == 0) {
            rs_add(written ? &g_hw : &g_hr, addr, size);
            if (written) B->direct_write = 1;
            g_pl_direct++;
            uint64_t range = (size + 3) & ~3ull, left = placed_left(addr);
            return (VkDescriptorBufferInfo){pb, poff, range <= left ? range : size};
        }
    }
    VkBuffer fb;
    uint64_t foff;
    uint8_t *fp;
    if (fwd_find(addr, size, align, &fb, &foff, &fp)) {
        if (written) {
            readback_guest((Readback){(uint8_t *)(uintptr_t)addr, fp, 1, size, size, size, 0});
            B->flush = 1;
        }
        return (VkDescriptorBufferInfo){fb, foff, (size + 3) & ~3ull};
    }
    if (!written && sr_find(addr, size, align, &fb, &foff)) return (VkDescriptorBufferInfo){fb, foff, (size + 3) & ~3ull};
    const uint8_t *src = addr && size ? cpu_src(addr, size) : NULL;
    VkBuffer b;
    uint64_t off;
    uint8_t *p = src ? stage_try(size, align, &b, &off) : NULL;
    if (!p) {   // unbound, not readable or no staging for it: zeros (robust access covers reads past the range)
        if (zero_gen != g_arena_gen || !zb || (align && zoff % align)) {
            uint8_t *p = stage_al(256, align, &zb, &zoff);
            memset(p, 0, 256);
            zero_gen = g_arena_gen;
        }
        return (VkDescriptorBufferInfo){zb, zoff, 256};
    }
    if (size >= (1u << 20)) big_note(addr, size, written ? "written storage" : "buffer");
    cj_copy(p, src, size);
    g_staged_bytes += size;
    if (direct && placed_left(addr)) g_pl_staged++;
    if (!written) sr_add(addr, size, b, off);
    if (written) {
        readback_guest((Readback){(uint8_t *)(uintptr_t)addr, p, 1, size, size, size, 0});
        B->flush = 1;
    }
    return (VkDescriptorBufferInfo){b, off, (size + 3) & ~3ull};
}

// The uniform buffer behind c[slot] of an NVN stage. The stage's program code (S.sh) supplies c1.
// A run is speculative until its Vulkan draw is actually recorded.
#define DEPTH_BATCH_LIMIT 64
static struct {
    const op_hdr *start, *last;
    p_bind_buf final;
    const uint8_t *src[DEPTH_BATCH_LIMIT];
    int n, committed;
    const op_hdr *range_last;
} depth_batch;

static VkDescriptorBufferInfo ubo_info(int st, int k, int slot, Binds *B) {
    uint64_t max = g.props.limits.maxUniformBufferRange < 0x10000 ? g.props.limits.maxUniformBufferRange : 0x10000;
    uint64_t align = g.props.limits.minUniformBufferOffsetAlignment;
    if (depth_batch.n && k == 0 && slot == 4) {
        VkBuffer b;
        uint64_t off, bytes = 96u * depth_batch.n;
        uint8_t *dst = stage_al(bytes, align, &b, &off);
        for (int i = 0; i < depth_batch.n; i++) memcpy(dst + 96*i, depth_batch.src[i], 96);
        return (VkDescriptorBufferInfo){b, off, bytes};
    }
    if (slot == 0 || slot == 2) {
        if (slot == 0 && B->ind_buf && st == NVN_SHADER_STAGE_COMPUTE) {   // (outside a pass: dispatches end it first)
            VkBuffer b;
            uint64_t off;
            uint8_t *p = stage_al(C0_BYTES, align, &b, &off);   // (the GPU writes the counts into it: its own)
            c0_fill(p, st, B->dispatch, B->base_instance);
            VkBufferCopy c = {B->ind_off, off + 0x200, 12};
            vkCmdCopyBuffer(g_cb, B->ind_buf, b, 1, &c);
            return (VkDescriptorBufferInfo){b, off, C0_BYTES};
        }
        int id = (slot == 0 ? BANK_C0 : BANK_C2) + k;
        BankInputs key = {0};
        if (slot == 0) {
            key.revision = c0_revision[st];
            memcpy(key.args, B->dispatch, 12);
            key.args[3] = B->base_instance;
        } else {
            key.revision = c2_revision[st];
            key.args[0] = B->pool_c2;
        }
        VkDescriptorBufferInfo out;
        if (same_bank(id, key, &out)) return out;
        _Alignas(16) uint8_t bank[C0_BYTES];
        if (slot == 0) c0_fill(bank, st, B->dispatch, B->base_instance);
        else if (B->pool_c2) c2_fill_pool(bank, st);
        else c2_fill(bank, st);
        return bank_stage(id, bank, C0_BYTES, align);
    }
    if (slot == 1) {
        const p_prog_stage *ps = &S.sh[k];
        if (ps->code && ps->c1 < ps->len) return buf_copy((uintptr_t)ps->code + ps->c1, ps->len - ps->c1, max, align, 0, 0, B);
    } else if (slot >= 3 && slot - 3 < 18) {
        // (the slot's last binding: UE's view and pass blocks stay bound from draw to draw. g_sr_rev moves when a write
        // takes any staged copy out of the reuse table, so its range has not been written since)
        static struct { uint64_t addr, size, gen, rev; VkDescriptorBufferInfo d; } last[3][18];
        const p_bind_buf *u = &S.ubo[st][slot - 3];
        int i = slot - 3;
        if (last[k][i].addr == u->addr && last[k][i].size == u->size && last[k][i].gen == g_arena_gen && last[k][i].rev == g_sr_rev) {
            ff_perf.reused_bytes += u->size;
            return last[k][i].d;
        }
        VkDescriptorBufferInfo d = buf_copy(u->addr, u->size, max, align, 0, 0, B);
        VkBuffer b;
        uint64_t off;
        last[k][i].gen = 0;   // (0: no run's)
        if (u->addr && u->size && u->size <= max && !dg_rec && sr_find(u->addr, u->size, align, &b, &off) && b == d.buffer && off == d.offset)
            last[k][i].addr = u->addr, last[k][i].size = u->size, last[k][i].gen = g_arena_gen, last[k][i].rev = g_sr_rev, last[k][i].d = d;
        return d;
    }
    return buf_copy(0, 0, max, align, 0, 0, B);
}

// TotK ssbo_slot / ubo_ptr: where a storage buffer's address comes from
static VkDescriptorBufferInfo ssbo_info(int st, const GfxShaderRes *r, Binds *B) {
    uint64_t max = g.props.limits.maxStorageBufferRange, align = g.props.limits.minStorageBufferOffsetAlignment;
    if (max > (64ull << 20)) max = 64ull << 20;
    int written = r->flags & 1;
    uint64_t addr = 0, size = 0;
    if (r->cbuf_slot == 0) {
        int off = (int)r->handle * 4, base = st == NVN_SHADER_STAGE_VERTEX ? 0x110 : st == NVN_SHADER_STAGE_FRAGMENT ? 0x510
                                            : st == NVN_SHADER_STAGE_COMPUTE ? 0x310 : -1;
        const p_bind_buf *b = NULL;
        if (st == NVN_SHADER_STAGE_COMPUTE && off >= 0x210 && off < 0x310 && (off - 0x210) % 16 == 0) b = &S.ubo[st][(off - 0x210) / 16];
        else if (base >= 0 && off >= base && off < base + 0x100 && (off - base) % 16 == 0) b = &S.ssbo[st][(off - base) / 16];
        if (b) addr = b->addr, size = b->size;
        else LOG_ONCE("vk: a storage buffer whose address is at c0+%#x (stage %d) is not mapped: zeros", off, st);
    } else if (r->cbuf_slot >= 3 && r->cbuf_slot - 3 < 18) {   // an address inside a user uniform block
        const p_bind_buf *u = &S.ubo[st][r->cbuf_slot - 3];
        uint64_t off = (uint64_t)r->handle * 4;
        const uint8_t *p = u->addr && u->size >= off + 8 ? cpu_src(u->addr + off, 8) : NULL;
        if (p) memcpy(&addr, p, 8);
        const pool_t *pl = addr ? nvn_pool_find(addr, 1) : NULL;
        if (pl) size = (uint64_t)(uintptr_t)pl->mem + pl->size - addr;   // no size field: up to the end of the pool
    } else {
        LOG_ONCE("vk: a storage buffer address in c%d+%#x is not mapped: zeros", r->cbuf_slot, r->handle * 4);
    }
    return buf_copy(addr, size, max, align, written, g_direct, B);
}

// One shader's resources into B with bindings moved by off. st: NVN stage, k: index into S.sh (0 vs, 1 fs, 2 cs).
// FF: a buffer texture / image slot with nothing usable bound (UE binds unused SRVs as null): a zero-filled texel buffer
// view (64 KiB) in the format the shader declares (images), else R32G32B32A32 of the declared sampled type (float
// default), instead of failing the draw. Reads give 0; writes go nowhere.
static VkBufferView dummy_texel_view(int storage, const GfxShaderRes *x) {
    static VkBuffer buf;
    static VkDeviceMemory mem;
    static VkBufferView views[64][2];
    if (!buf) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 65536,
                                  VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        if (vkCreateBuffer(g.dev, &bci, NULL, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g.dev, buf, &mr);
        int mt = pick_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)(mt < 0 ? 0 : mt)};
        if (vkAllocateMemory(g.dev, &mai, NULL, &mem) != VK_SUCCESS) return VK_NULL_HANDLE;
        vkBindBufferMemory(g.dev, buf, mem, 0);
        void *p;
        if (mt >= 0 && vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS) memset(p, 0, 65536), vkUnmapMemory(g.dev, mem);
    }
    static const VkFormat img_fmt[40] = {   // GfxShaderAnswers.img_format codes (img_format_code)
        VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT,
        VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT,
        VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM,
        VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM,
        VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_UINT,
        VK_FORMAT_R32G32_SINT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT,
        VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UNORM,
        VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT,
        VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    int fi = storage && x->format < 40 ? x->format : 0;
    if (!views[fi][storage]) {
        VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, buf, img_fmt[fi], 0, VK_WHOLE_SIZE};
        if (vkCreateBufferView(g.dev, &ci, NULL, &views[fi][storage]) != VK_SUCCESS) views[fi][storage] = VK_NULL_HANDLE;
    }
    return views[fi][storage];
}

// A texel view of texture `id` for this draw: made once per draw (pool arrays repeat the views of the bound slots).
static VkBufferView texel_view_memo(uint32_t id, int written, Binds *B) {
    uint32_t key = id << 1 | (written != 0);
    for (int i = 0; i < B->ntv; i++)
        if (B->tv_id[i] == key) return B->tv[i];
    VkBufferView v = texel_view(id, written, &B->flush, &B->direct_write);
    if (v && B->ntv < 16) B->tv_id[B->ntv] = key, B->tv[B->ntv++] = v;
    return v;
}

static int has_pool_arrays(const GfxShader *s) {   // (a shader's resources never change)
    static struct { const GfxShader *s; int has; } memo[1024];
    uint64_t i = ((uint64_t)(uintptr_t)s >> 5) * 0x9E3779B97F4A7C15ull >> 54;
    if (memo[i].s == s) return memo[i].has;
    int has = 0;
    for (int kind = GFX_RES_TEX; kind < GFX_RES_KINDS; kind++) {
        const GfxShaderRes *r;
        int n = gfx_shader_resources(s, kind, &r);
        for (int j = 0; j < n; j++)
            if (pool_array(&r[j])) has = 1;
    }
    memo[i].s = s, memo[i].has = has;
    return has;
}

// FF (replay speed): the view and sampler each texture and image slot of a stage had last: most stay bound while the
// shader and the other slots change. The answers hold until an image goes, or a texture or sampler ID is registered
// again; a new frame asks again (tex_trim's last use).
typedef struct { uint64_t h, key; VkSampler sm; VkImageView v; } SlotView;
static SlotView g_slotv[3][128 + 16];
static struct { uint64_t views, texs, samplers, frame; } g_slotv_of;
static void slot_views_check(void) {
    if (g_slotv_of.views == view_epoch && g_slotv_of.texs == g_treg_rev && g_slotv_of.samplers == g_sreg_rev &&
        g_slotv_of.frame == st.presents) return;
    memset(g_slotv, 0, sizeof g_slotv);
    g_slotv_of.views = view_epoch, g_slotv_of.texs = g_treg_rev, g_slotv_of.samplers = g_sreg_rev, g_slotv_of.frame = st.presents;
}

static void stage_binds(const GfxShader *s, int st, int k, uint32_t off, Binds *B) {
    B->pool_c2 = has_pool_arrays(s);
    slot_views_check();
    int memo = !dg_rec && !pd_frame_on();
    for (int kind = 0; kind < GFX_RES_KINDS; kind++) {
        const GfxShaderRes *r;
        int n = gfx_shader_resources(s, kind, &r);
        for (int i = 0; i < n; i++) {
            const GfxShaderRes *x = &r[i];
            int pool = pool_array(x);
            if (pool) B->npool++;
            VkDescriptorType t = descriptor_type(kind, x);
            uint32_t cnt = x->count ? x->count : 1;
            if (kind == GFX_RES_UBO || kind == GFX_RES_SSBO) {
                binds_buffer(B, x->binding + off, t, kind == GFX_RES_UBO ? ubo_info(st, k, x->slot, B) : ssbo_info(st, x, B));
                continue;
            }
            int storage = kind == GFX_RES_IMG, buffer = (x->type & 0xff) == 2;
            // FF: whole arrays (UE5's distance field / Lumen passes sample texture arrays of 32): as many entries as
            // the Binds arrays have room for; a longer one is no valid write and the draw falls back
            uint32_t room = buffer ? MAX_TEXELS - (uint32_t)B->nbv : MAX_IMAGES - (uint32_t)B->nii;
            if (cnt > room) {
                LOG_ONCE("vk: a texture array of %u entries is not bound (room for %u)", cnt, room);
                B->bad = 1;
                cnt = room;
            }
            uint64_t *to = binds_add(B, x->binding + off, t, cnt);
            if (buffer) {
                for (uint32_t e = 0; e < cnt; e++) {
                    int slot = pool ? (int)e - 1 : x->slot >= 0 ? x->slot + (int)e : -1;
                    uint64_t h = slot < 0 ? 0 : storage ? (slot < 16 ? S.img[st][slot] : 0) : (slot < 128 ? S.tex[st][slot] : 0);
                    const TexReg *ptr = pool && h ? tex_reg((uint32_t)(h & 0xfffff)) : NULL;
                    if (pool && (!ptr || ptr->t.d.target != NVN_TEXTURE_TARGET_BUFFER)) {   // (not a buffer: unused here)
                        VkBufferView none = dummy_texel_view(storage, x);
                        if (!none) B->bad = 1;
                        to[e] = (uint64_t)(uintptr_t)none;
                        continue;
                    }
                    VkBufferView v = slot >= 0 ? texel_view_memo((uint32_t)(h & 0xfffff), storage && (x->flags & 4), B)
                                               : VK_NULL_HANDLE;
                    if (pd_frame_on() && pool)
                        rt_log("vk: pass dump bind: stage %d pool texel buffer binding %u entry %u (slot %d): id %u%s", st,
                               x->binding, e, slot, (unsigned)(h & 0xfffff), v ? "" : " (dummy)");
                    if (!v) {
                        static int nlog;
                        if (nlog < 8) {
                            nlog++;
                            const TexReg *tr = slot >= 0 ? tex_reg((uint32_t)(h & 0xfffff)) : NULL;
                            rt_log("vk: no texel buffer for %s slot %d entry %u (stage %d, handle %#llx): %s target %d "
                                   "format %#x width %u at %p", storage ? "image" : "texture", x->slot, e, st,
                                   (unsigned long long)h, tr ? "registered" : "not registered", tr ? (int)tr->t.d.target : -1,
                                   tr ? tr->t.d.format : 0, tr ? tr->t.d.width : 0, tr ? (const void *)tr->t.mem : NULL);
                        }
                        v = dummy_texel_view(storage, x);
                    }
                    if (!v) B->bad = 1;
                    to[e] = (uint64_t)(uintptr_t)v;
                }
                B->nbv += (int)cnt, B->n += (int)cnt;
                continue;
            }
            B->nii += (int)cnt, B->n += 2 * (int)cnt;
            if (!storage && (x->type & 0xff) == 0) {   // FF: a sampler array (pool arrays): samplers only
                for (uint32_t e = 0; e < cnt; e++)
                    to[2 * e] = (uint64_t)(uintptr_t)sampler_get(pool ? pool_sampler_id(st, e) : 0), to[2 * e + 1] = 0;
                continue;
            }
            for (uint32_t e = 0; e < cnt; e++) {
                int slot = pool ? (int)e - 1 : x->slot >= 0 ? x->slot + (int)e : -1;
                uint64_t h = 0;
                if (slot >= 0) h = storage ? (slot < 16 ? S.img[st][slot] : 0) : (slot < 128 ? S.tex[st][slot] : 0);
                uint32_t tid = (uint32_t)(h & 0xfffff), sid = (uint32_t)(h >> 20 & 0xfff);
                if (!storage && x->samp_slot >= 0 && x->samp_slot < 32) sid = (uint32_t)(S.samp[st][x->samp_slot] >> 20 & 0xfff);
                SlotView *q = memo && !pool && h ? &g_slotv[k][storage ? 128 + slot : slot] : NULL;
                uint64_t key = (uint64_t)x->type << 32 | (uint64_t)sid << 1 | (uint64_t)storage;
                if (q && q->h == h && q->key == key) {
                    ff_perf.view_hits++;
                    g_tex_bound++;
                    to[2 * e] = (uint64_t)(uintptr_t)q->sm, to[2 * e + 1] = (uint64_t)(uintptr_t)q->v;
                    continue;
                }
                if (pool) {   // (the sampler comes from the pool sampler array; a buffer or an unbound slot: a dummy)
                    const TexReg *ptr = h ? tex_reg(tid) : NULL;
                    if (!ptr || ptr->t.d.target == NVN_TEXTURE_TARGET_BUFFER) slot = -1;
                }
                VkImageView v = slot >= 0 ? reg_view(tid, x->type, storage) : VK_NULL_HANDLE;
                if (pool && pd_frame_on() && slot >= 0)
                    rt_log("vk: pass dump bind: stage %d pool %s binding %u entry %u (slot %d): id %u%s", st,
                           storage ? "image" : "texture", x->binding, e, slot, tid, v ? "" : " (dummy)");
                if (!pool && pd_frame_on() && e < 4) {   // FF_GFX_PASS_DUMP: what each draw of the frame samples
                    const TexReg *tr = slot >= 0 ? tex_reg(tid) : NULL;
                    rt_log("vk: pass dump bind: stage %d %s binding %u slot %d entry %u type %#x: id %u -> %#llx %ux%ux%u "
                           "target %d fmt %#x%s", st, storage ? "image" : "texture", x->binding, x->slot, e, x->type, tid,
                           tr ? (unsigned long long)(uintptr_t)tr->t.mem : 0ull, tr ? tr->t.d.width : 0,
                           tr ? tr->t.d.height : 0, tr ? tr->t.d.depth : 0, tr ? (int)tr->t.d.target : -1,
                           tr ? tr->t.d.format : 0, v ? "" : " (dummy)");
                }
                if (!v && !pool && !storage && st == NVN_SHADER_STAGE_FRAGMENT)
                    B->missing_fs |= 1u << ((unsigned)slot < 31 ? slot : 31);
                if (!v && slot >= 0 && tex_reg(tid)) {
                    ff_perf.bad_views++;
                    static int view_logs;
                    if (view_logs++ < 4) {
                        const uint8_t *key = gfx_shader_key(s);
                        rt_log("vk: incompatible view shader %02x%02x%02x%02x stage %d binding %u slot %d texture %u pool %d",
                               key[0], key[1], key[2], key[3], st, x->binding, slot, tid, pool);
                    }
                }
                VkSampler sm = storage ? VK_NULL_HANDLE : sampler_get(sid);
                if (v) {
                    g_tex_bound++;
                    slot_views_check();   // (making the view's image may have freed others)
                    if (q) *q = (SlotView){h, key, sm, v};
                } else v = dummy_view(view_type_of(x->type), (x->type & 0x200) != 0, storage), g_tex_dummy++;
                to[2 * e] = (uint64_t)(uintptr_t)sm, to[2 * e + 1] = (uint64_t)(uintptr_t)v;
            }
        }
    }
}

// ---- answers for the translator from the bound state
static uint8_t tex_answer_of(const tex_t *t, const view_t *v) {
    switch (v && v->set_target ? v->target : t->d.target) {
    case NVN_TEXTURE_TARGET_1D: return GFX_TEX_1D;
    case NVN_TEXTURE_TARGET_3D: return GFX_TEX_3D;
    case NVN_TEXTURE_TARGET_1D_ARRAY: return GFX_TEX_1D_ARRAY;
    case NVN_TEXTURE_TARGET_2D_ARRAY: return GFX_TEX_2D_ARRAY;
    case NVN_TEXTURE_TARGET_2D_MULTISAMPLE: return GFX_TEX_2D_MS;
    case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return GFX_TEX_2D_MS_ARRAY;
    case NVN_TEXTURE_TARGET_CUBEMAP: return GFX_TEX_CUBE;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return GFX_TEX_CUBE_ARRAY;
    case NVN_TEXTURE_TARGET_BUFFER: return GFX_TEX_BUFFER;
    default: return GFX_TEX_2D;
    }
}
static uint8_t tex_answer(uint32_t id) {
    const TexReg *r = tex_reg(id);
    return r ? tex_answer_of(&r->t, r->has_v ? &r->v : NULL) : 0;
}

static uint8_t img_format_of(const tex_t *t) {   // Ryujinx TextureFormat order (gfx_shader.c fmt_names)
    TexVkFormat tf;
    if (!tex_vk_format(t->d.format, &tf)) return 0;
    switch (tf.vk) {
    case VK_FORMAT_R8_UNORM: return 1; case VK_FORMAT_R8_SNORM: return 2; case VK_FORMAT_R8_UINT: return 3;
    case VK_FORMAT_R8_SINT: return 4; case VK_FORMAT_R16_SFLOAT: return 5; case VK_FORMAT_R16_UNORM: return 6;
    case VK_FORMAT_R16_SNORM: return 7; case VK_FORMAT_R16_UINT: return 8; case VK_FORMAT_R16_SINT: return 9;
    case VK_FORMAT_R32_SFLOAT: return 10; case VK_FORMAT_R32_UINT: return 11; case VK_FORMAT_R32_SINT: return 12;
    case VK_FORMAT_R8G8_UNORM: return 13; case VK_FORMAT_R8G8_SNORM: return 14; case VK_FORMAT_R8G8_UINT: return 15;
    case VK_FORMAT_R8G8_SINT: return 16; case VK_FORMAT_R16G16_SFLOAT: return 17; case VK_FORMAT_R16G16_UNORM: return 18;
    case VK_FORMAT_R16G16_SNORM: return 19; case VK_FORMAT_R16G16_UINT: return 20; case VK_FORMAT_R16G16_SINT: return 21;
    case VK_FORMAT_R32G32_SFLOAT: return 22; case VK_FORMAT_R32G32_UINT: return 23; case VK_FORMAT_R32G32_SINT: return 24;
    case VK_FORMAT_R8G8B8A8_UNORM: return 25; case VK_FORMAT_R8G8B8A8_SNORM: return 26; case VK_FORMAT_R8G8B8A8_UINT: return 27;
    case VK_FORMAT_R8G8B8A8_SINT: return 28; case VK_FORMAT_R16G16B16A16_SFLOAT: return 29;
    case VK_FORMAT_R16G16B16A16_UNORM: return 30; case VK_FORMAT_R16G16B16A16_SNORM: return 31;
    case VK_FORMAT_R16G16B16A16_UINT: return 32; case VK_FORMAT_R16G16B16A16_SINT: return 33;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 34; case VK_FORMAT_R32G32B32A32_UINT: return 35;
    case VK_FORMAT_R32G32B32A32_SINT: return 36; case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 37;
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: return 38; case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return 39;
    default: return 0;
    }
}
static uint8_t img_format_code(uint32_t id) {
    const TexReg *r = tex_reg(id);
    return r ? img_format_of(&r->t) : 0;
}

static int format_type(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32: return GFX_TYPE_UINT;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT: return GFX_TYPE_SINT;
    default: return GFX_TYPE_FLOAT;
    }
}

// FF (replay speed): the answers of each stage (k: 0 vs, 1 fs, 2 cs) are kept with the state they came from, and only
// what differs is answered again. They used to be made for every draw: 48 lookups in the registration table, mostly for
// slots an earlier program left bound.
typedef struct {
    uint64_t tex[32], img[16], reg;   // reg: g_treg_rev at the last full pass (0: never)
    uint64_t bound;                   // c2_revision of the stage tex and img were compared at
    uint32_t va[16];
    VkFormat cfmt[8];
    int ncolor;
    GfxShaderAnswers a;
    uint64_t ah;                      // hash of a and k
    const uint8_t *ctl, *code;        // the last lookup under ah, valid with s
    uint32_t len;
    const GfxShader *s;
} AnswersMemo;
static AnswersMemo g_ans[3];

static AnswersMemo *answers_memo(int k, int st, const uint8_t *ctl) {
    AnswersMemo *m = &g_ans[k];
    GfxShaderAnswers *a = &m->a;
    int all = m->reg != g_treg_rev, changed = all;
    if (all) memset(a, 0, sizeof *a), m->reg = g_treg_rev;
    int same = !all && m->bound == c2_revision[st];   // (moves with every changed handle)
    m->bound = c2_revision[st];
    if (!same && (all || memcmp(m->tex, S.tex[st], sizeof m->tex)))
        for (int i = 0; i < 32; i++) {
            uint64_t h = S.tex[st][i];
            if (!all && m->tex[i] == h) continue;
            m->tex[i] = h;
            a->tex_type[i] = h && (h & 0xfffff) < g_ntreg ? g_tans[h & 0xfffff][0] : 0;
            changed = 1;
        }
    if (!same && (all || memcmp(m->img, S.img[st], sizeof m->img)))
        for (int i = 0; i < 16; i++) {
            uint64_t h = S.img[st][i];
            if (!all && m->img[i] == h) continue;
            m->img[i] = h;
            int known = h && (h & 0xfffff) < g_ntreg;
            a->img_type[i] = known ? g_tans[h & 0xfffff][0] : 0;
            a->img_format[i] = known ? g_tans[h & 0xfffff][1] : 0;
            changed = 1;
        }
    if (k == 0 && (all || memcmp(m->va, S.va, sizeof m->va))) {
        memcpy(m->va, S.va, sizeof m->va);
        for (int i = 0; i < 16; i++) {
            va_st va;
            memcpy(&va, &S.va[i], sizeof va);
            int type = GFX_TYPE_FLOAT;
            if (va.fmt) vk_vertex_format((int)va.fmt, &type);
            a->attr_type[i] = (uint8_t)type;
        }
        changed = 1;
    }
    if (k == 1 && (all || m->ncolor != S.ncolor || memcmp(m->cfmt, S.cfmt, sizeof m->cfmt))) {
        memcpy(m->cfmt, S.cfmt, sizeof m->cfmt);
        m->ncolor = S.ncolor;
        for (int i = 0; i < 8; i++) a->frag_out_type[i] = i < S.ncolor ? (uint8_t)format_type(S.cfmt[i]) : 0;
        changed = 1;
    }
    if (k == 2) {   // compute shared memory bytes (FF: inferred from dumps)
        uint32_t shared;
        memcpy(&shared, ctl + 0x754, 4);
        if (shared != a->shared_bytes) a->shared_bytes = shared, changed = 1;
    }
    if (changed) m->ah = hash64(a, sizeof *a) ^ (uint64_t)k, m->s = NULL;
    return m;
}

// Last results of gfx_shader_get by (control, code, answers): the cache key hashes the whole code, too slow per draw.
// Program code the game rewrites in place at the same address would be missed (programs here are loaded once).
typedef struct { const uint8_t *ctl, *code; uint32_t len; uint64_t ah; const GfxShader *s; } Memo;
static Memo g_memo[1024][4];   // (one place each: a dozen pairs of a frame's shaders kept throwing each other out, and
                               // each such draw hashed its code again, 50 to 90 KiB a frame)
static uint64_t g_memo_hits;

// The translated shader of stage k (0 vs, 1 fs, 2 cs), NULL when unbound, unreadable or not translated.
static const GfxShader *stage_shader(int k, int *unbound) {
    static const int nvn_st[3] = {NVN_SHADER_STAGE_VERTEX, NVN_SHADER_STAGE_FRAGMENT, NVN_SHADER_STAGE_COMPUTE};
    static const int gfx_st[3] = {GFX_STAGE_VS, GFX_STAGE_FS, GFX_STAGE_CS};
    const p_prog_stage *ps = &S.sh[k];
    *unbound = !ps->ctl || !ps->code || !ps->len;
    if (*unbound) return NULL;
    if (!guest_src((uintptr_t)ps->ctl, 0x880) || !guest_src((uintptr_t)ps->code, ps->len)) return NULL;
    AnswersMemo *w = answers_memo(k, nvn_st[k], ps->ctl);
    if (w->s && w->ctl == ps->ctl && w->code == ps->code && w->len == ps->len) {   // (as the stage's last draw)
        g_memo_hits++;
        return w->s;
    }
    uint64_t ah = w->ah;
    Memo *set = g_memo[(hash64(&ps->ctl, sizeof ps->ctl) ^ ah) % 1024], *m = set;
    for (int i = 0; i < 4; i++)
        if (set[i].ctl == ps->ctl && set[i].ah == ah && set[i].code == ps->code && set[i].len == ps->len) { m = &set[i]; break; }
    if (m->ctl == ps->ctl && m->code == ps->code && m->len == ps->len && m->ah == ah) {
        g_memo_hits++;
    } else {
        const GfxShader *s = gfx_shader_get(gfx_st[k], ps->ctl, ps->code, ps->len, NULL, &w->a);
        if (!s && gfx_shader_unread()) return NULL;
        memmove(set + 1, set, 3 * sizeof *set);   // (the newest first)
        *(m = set) = (Memo){ps->ctl, ps->code, ps->len, ah, s};
    }
    w->ctl = ps->ctl, w->code = ps->code, w->len = ps->len, w->s = m->s;
    return m->s;
}

// ---- graphics pipelines
static VkBlendFactor blend_factor(unsigned f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: LOG_ONCE("vk: unknown NVN blend factor %#x, using ONE", f); return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(unsigned e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkStencilOp stencil_op(unsigned o) { return o >= 1 && o <= 8 ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }

#define ZERO_BINDING 16u   // vertex binding of attributes the game left without a format: one 32-bit zero
typedef struct {
    const GfxShader *vs, *fs;
    VkFormat cfmt[8], dfmt, sfmt;
    uint32_t ncolor, samples, topo_class, nattr, nbind, poly_mode, depth_clamp, a2c, layered, batched;
    VkVertexInputAttributeDescription attr[32];
    VkVertexInputBindingDescription bind[17];
    VkPipelineColorBlendAttachmentState cb[8];
} GKey;
// One pipeline to make. Its layout exists already; its modules are made with it (pipe_build), on the builder's thread.
// The lists the pipelines are in only ever grow at their heads: read without a lock, added to under g_pipes_lock (the
// replay thread and the builder threads, which prepare what is announced themselves; also the layouts).
enum { PB_PREPARING, PB_QUEUED, PB_BUILDING, PB_READY, PB_FAILED };
typedef struct PipeBuild {
    struct PipeBuild *next;   // in the queue
    int state;                // PB_*: READY and FAILED are set last (release), by the thread that built it
    uint8_t compute, quiet;   // quiet: from a recipe (1) or announced (2): not counted as one a draw was missing
    uint8_t queue;            // PQ_*, while it is queued
    uint8_t wanted, known;    // a draw or dispatch has asked for it; it is in the package's recipes or in the history
    int8_t by;                // the builder thread that makes it (pb.thread), -1: none of them
    uint64_t missed_at;       // st.presents + 1 at the first draw left out for it (the replay thread's)
} PipeBuild;
typedef struct GPipe { PipeBuild b; struct GPipe *next; uint64_t h; GKey k; VkPipeline p; Layout *l; uint32_t fs_off; } GPipe;
typedef struct CPipe { PipeBuild b; struct CPipe *next; const GfxShader *cs; VkPipeline p; Layout *l; } CPipe;
static GPipe *g_gpipes[1024];
static PlatMutex g_pipes_lock = PLAT_MUTEX_INIT;
static uint64_t g_npipes_real, g_pipe_fail;
// How a pipeline that does not exist yet is asked for: made before the call returns; the rest leave it to the builder
// threads, by urgency: a queued submission will wait for it, a draw goes without it (NULL for now), a queued submission
// has a draw that can, it is in a recipe (the caller collects it: warm_recipes), it is only likely to be used one day
enum { PIPE_WAIT, PIPE_MUST, PIPE_SKIP, PIPE_SOON, PIPE_QUEUE, PIPE_BACK };
enum { PQ_MUST, PQ_NOW, PQ_SOON, PQ_BOOT, PQ_BACK, PQ_N };   // the builder threads' queues, in the order they are served


// The capture contains runs of identical masked-depth meshes differing only
// in the vertex transform. Never cross another state update, query or barrier.
// Only this depth shader has been checked for absence of primitive ID and
// storage side effects. Consecutive triangle lists share all state, including
// vertex streams. Never cross a bind, query boundary or command handle.
static int depth_ranges(const GKey *k, int count, const op_hdr **last) {
    static const uint8_t key[8] = {0xc0,0x1f,0x6b,0xdf,0x09,0xaf,0x3a,0x15};
    const op_hdr *h = depth_batch.start;
    if (!h || dg_on || dg_rec || k->fs || k->ncolor || k->layered || S.gs || S.ds.st ||
        !S.ds.dw || !S.ds.dt || S.restart.enable || memcmp(gfx_shader_key(k->vs), key, 8)) return 0;
    const p_draw_idx *first = nvn_op_payload(h);
    if (first->prim != NVN_DRAW_PRIMITIVE_TRIANGLES || first->instances != 1 ||
        first->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT || count <= 0 || count % 3) return 0;
    static int enabled = -1;
    if (enabled < 0) enabled = ff_cfg_on("gfx_depth_ranges", 1);
    if (!enabled) return 0;
    int extra = 0;
    while (extra < 63 && count < 1048576) {
        h = nvn_op_next(h);
        if (h->op != OP_DRAW_IDX) break;
        const p_draw_idx *d = nvn_op_payload(h);
        if (d->prim != first->prim || d->itype != first->itype || d->instances != 1 ||
            d->base_vertex != first->base_vertex || d->base_instance != first->base_instance ||
            d->count <= 0 || d->count % 3 || d->count > 1048576 - count ||
            d->ibuf != first->ibuf + 2ull * count) break;
        count += d->count;
        *last = h;
        extra++;
    }
    if (!extra || !guest_src(first->ibuf, 2ull * count)) return 0;
    return extra;
}

static int depth_instances(const GKey *k) {
    static const uint8_t vs[8] = {0x20,0x0b,0x61,0xaf,0xdb,0x0a,0xec,0x7d};
    // All four alpha tests retain their own fragment bindings. The run
    // scanner permits only vertex slot 1 updates, never pixel state changes.
    static const uint8_t masks[][8] = {
        {0x7d,0x1a,0xb5,0x35,0x05,0xf5,0x18,0x0f},
        {0xa8,0xbc,0x86,0x6e,0x06,0x58,0xc7,0x9b},
        {0x35,0x94,0xaf,0x82,0x4d,0xdb,0x67,0x2b},
        {0xcc,0x31,0xff,0x3a,0x5b,0x23,0x1d,0x38}
    };
    static const uint8_t solid_vs[8] = {0xc0,0x1f,0x6b,0xdf,0x09,0xaf,0x3a,0x15};
    const op_hdr *first = depth_batch.start;
    if (!first || k->ncolor || k->layered || S.gs || !S.ds.dw || !S.ds.dt || S.ds.st ||
        dg_on || dg_rec) return 0;
    if (k->fs) {
        if (memcmp(gfx_shader_key(k->vs), vs, 8)) return 0;
        int match = 0;
        for (size_t j = 0; j < sizeof masks / sizeof *masks; j++)
            if (!memcmp(gfx_shader_key(k->fs), masks[j], 8)) { match = 1; break; }
        if (!match) return 0;
    } else if (memcmp(gfx_shader_key(k->vs), solid_vs, 8)) return 0;
    const p_draw_idx *draw = nvn_op_payload(first);
    if (draw->instances != 1 || draw->base_instance || draw->prim != NVN_DRAW_PRIMITIVE_TRIANGLES) return 0;
    for (uint32_t i = 0; i < k->nbind; i++)
        if (k->bind[i].inputRate != VK_VERTEX_INPUT_RATE_VERTEX) return 0;
    static int enabled = -1;
    if (enabled < 0) enabled = ff_cfg_on("gfx_depth_batch", 1);
    if (!enabled) return 0;
    int count = 0;
    const op_hdr *h = first;
    const p_bind_buf *u = &S.ubo[NVN_SHADER_STAGE_VERTEX][1];
    for (;;) {
        if (u->size != 800 || rs_hit(&g_hw,u->addr,96)) break;
        const uint8_t *src = guest_src(u->addr,96);
        if (!src) break;
        depth_batch.src[count++] = src;
        depth_batch.last = h;
        depth_batch.final = *u;
        if (count == DEPTH_BATCH_LIMIT) break;
        h = nvn_op_next(h);
        if (h->op != OP_BIND_UBO) break;
        u = nvn_op_payload(h);
        if (u->stage != NVN_SHADER_STAGE_VERTEX || u->index != 1) break;
        h = nvn_op_next(h);
        // UE sometimes rebinds the exact same vertex ranges after the transform.
        // Skip only byte-identical bindings, so no state needs restoring.
        if (h->op == OP_BIND_VBUF) {
            const p_bind_vbuf *v = nvn_op_payload(h);
            if ((unsigned)v->first >= 16 || v->n <= 0 || v->n > 16 - v->first ||
                memcmp(&S.vb[v->first], v->r, sizeof v->r[0] * v->n)) break;
            h = nvn_op_next(h);
        }
        if (h->op != OP_DRAW_IDX || memcmp(nvn_op_payload(h),draw,sizeof *draw)) break;
    }
    return count > 1 ? count : 0;
}

// A recipe contains no process pointers or driver binaries. It describes an
// observed pipeline using shader pack keys and the fixed-width state from GKey.
typedef struct {
    uint32_t magic, size, compute, has_fs;
    uint8_t first[32], second[32];
    uint8_t state[sizeof(GKey) - offsetof(GKey, cfmt)];
} PipelineRecipe;
#define PIPE_MAGIC 0x314a584eu
static int warming;
static PlatFile *history_file;
static uint64_t history_size;
// Local profile for pipelines seen between manual captures. Append complete
// records only. A torn tail is ignored on the next start.
typedef struct { PipelineRecipe value; uint64_t checksum; } HistoryRow;
#define HISTORY_ROWS 2048
// Pipelines the game wanted with a fragment shader the pack lacks: the same rows, `second` being the name of the
// shader's miss record. tools/nx2jaguar_pipelines.py --misses turns them into recipes once the shader is translated, so
// that the shader and its pipeline ship together (else every shader shipped costs a build in the next session).
static PlatFile *missed_file;
static uint64_t missed_size;

// The builder threads: they make the queued pipelines and write the rows above. pb.m guards the queue, the states and
// the row list; pb.files the two files.
typedef struct RowJob { struct RowJob *next; int missed; HistoryRow row; } RowJob;
typedef struct ProgJob { struct ProgJob *next; int stage; uint32_t len; uint8_t ctl[]; } ProgJob;   // the control section, the code
enum { SKIP_NONE, SKIP_EFFECTS, SKIP_ANY };
static struct {
    PlatMutex m, files;
    PlatCond work, done;
    PipeBuild *head[PQ_N], *tail[PQ_N];
    RowJob *rows, *rows_tail;
    ProgJob *progs, *progs_tail;
    uint64_t prog_bytes;   // in that list
    PlatThread *thread[8];
    int threads, skip;   // skip: SKIP_*, the draws that may be left out until their pipeline exists (gfx_pipeline_skip)
    int scan;            // gfx_pipeline_scan: queued submissions are read ahead of their replay (scan_ahead)
    int ahead, paused;   // how many announced pipelines may be made (0: there is no table, pipe_ahead.c); they wait: too little memory left
    uint64_t built_ahead, ahead_ns, used_ahead;   // announced pipelines made, their time, and those a draw has used
    uint64_t scanned, scan_ns, scan_found;        // submissions read ahead of their replay (scan_ahead), what they lacked
    uint64_t waits, wait_ns, wait_max;            // the replay thread's builds and waits
    uint64_t first[PB_FAILED + 1];                // new pipelines by their state when a draw or dispatch first asked for them
} pb;

static void row_write(const RowJob *j) {
    plat_mutex_lock(&pb.files);
    PlatFile *f = j->missed ? missed_file : history_file;
    uint64_t *size = j->missed ? &missed_size : &history_size;
    if (f && *size < HISTORY_ROWS * sizeof(HistoryRow) &&
        plat_pwrite(f, &j->row, sizeof j->row, *size) == sizeof j->row) *size += sizeof j->row;
#ifndef FF_PS4
    static int init;
    static PlatFile *file;
    static uint64_t offset;
    if (!init) {
        init = 1;
        const char *path = plat_getenv("FF_PIPELINE_RECORD");
        if (path && *path && (file = plat_open(path, 1))) plat_truncate(file, 0);
    }
    if (file && !j->missed && plat_pwrite(file, &j->row.value, sizeof j->row.value, offset) == sizeof j->row.value)
        offset += sizeof j->row.value;
#endif
    plat_mutex_unlock(&pb.files);
}

// Records a pipeline: k, or cs alone; missed: the name (a key) of the fragment shader's miss record
static void pipeline_note(const GKey *k, const GfxShader *cs, const uint8_t *missed) {
    RowJob *j = calloc(1, sizeof *j);
    if (!j) return;
    PipelineRecipe *r = &j->row.value;
    r->magic = PIPE_MAGIC, r->size = sizeof *r, r->compute = cs != NULL, r->has_fs = k && (k->fs || missed);
    memcpy(r->first, gfx_shader_key(cs ? cs : k->vs), 32);
    if (k) {
        if (r->has_fs) memcpy(r->second, missed ? missed : gfx_shader_key(k->fs), 32);
        memcpy(r->state, (const uint8_t *)k + offsetof(GKey, cfmt), sizeof r->state);
    }
    j->row.checksum = hash64(r, sizeof *r);
    j->missed = missed != NULL;
    if (!pb.threads) {
        row_write(j);
        free(j);
        return;
    }
    plat_mutex_lock(&pb.m);
    if (pb.rows) pb.rows_tail->next = j;
    else pb.rows = j;
    pb.rows_tail = j;
    plat_cond_signal(&pb.work);
    plat_mutex_unlock(&pb.m);
}

static VkResult gpipe_create(GPipe *gp);
static VkResult cpipe_create(CPipe *c);
#ifndef FF_PS4
// The compile-only run (vk_compile_main): what each pipeline took
static int compile_only;
static uint64_t cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void compile_line(const PipeBuild *b, uint64_t ns, uint64_t cpu) {
    const GKey *k = b->compute ? NULL : &((const GPipe *)b)->k;
    const uint8_t *a = gfx_shader_key(k ? k->vs : ((const CPipe *)b)->cs), *f = k && k->fs ? gfx_shader_key(k->fs) : NULL;
    char fs[17] = "-";
    if (f) snprintf(fs, sizeof fs, "%02x%02x%02x%02x%02x%02x%02x%02x", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
    rt_log("compile: %s %02x%02x%02x%02x%02x%02x%02x%02x %s %.2f ms, %.2f ms of CPU time", k ? "graphics" : "compute",
           a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], fs, ns / 1e6, cpu / 1e6);
}
#endif
// Records a pipeline at its first use (any thread, once); one announced or found ahead that nothing draws is not
static void pipe_used(PipeBuild *b) {
    if (__atomic_load_n(&b->known, __ATOMIC_RELAXED) || __atomic_exchange_n(&b->known, 1, __ATOMIC_ACQ_REL)) return;
    pipeline_note(b->compute ? NULL : &((GPipe *)b)->k, b->compute ? ((CPipe *)b)->cs : NULL, NULL);
    if (b->quiet == 2) __atomic_fetch_add(&pb.used_ahead, 1, __ATOMIC_RELAXED);
}

// Makes a pipeline whose state is PB_BUILDING (any thread; bg: a builder thread)
static void pipe_build(PipeBuild *b, int bg) {
    uint64_t start = plat_now_ns();
#ifndef FF_PS4
    uint64_t cpu = compile_only ? cpu_ns() : 0;
#endif
    VkResult r = b->compute ? cpipe_create((CPipe *)b) : gpipe_create((GPipe *)b);
#ifndef FF_PS4
    static int slow = -1;   // FF_PIPELINE_SLOW=ms: a build takes at least that long (the console's: 150 to 250), not the recipes'
    if (slow < 0) {
        const char *e = plat_getenv("FF_PIPELINE_SLOW");
        slow = e ? atoi(e) : 0;
    }
    for (uint64_t end = start + (uint64_t)slow * 1000000ull; b->quiet != 1 && plat_now_ns() < end;) plat_sleep_ms(1);
#endif
    uint64_t ns = plat_now_ns() - start;
#ifndef FF_PS4
    if (compile_only) compile_line(b, ns, cpu_ns() - cpu);
#endif
    if (!b->quiet) {
        __atomic_fetch_add(bg ? &ff_perf.pipeline_bg : &ff_perf.pipeline_new, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(bg ? &ff_perf.pipeline_bg_ns : &ff_perf.pipeline_ns, ns, __ATOMIC_RELAXED);
    }
    if (r == VK_SUCCESS) __atomic_fetch_add(&g_npipes_real, !b->compute, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&g_pipe_fail, 1, __ATOMIC_RELAXED);
    plat_mutex_lock(&pb.m);
    __atomic_store_n(&b->state, r == VK_SUCCESS ? PB_READY : PB_FAILED, __ATOMIC_SEQ_CST);
    plat_cond_broadcast(&pb.done);
    plat_mutex_unlock(&pb.m);
    if (r == VK_SUCCESS && __atomic_load_n(&b->wanted, __ATOMIC_SEQ_CST)) pipe_used(b);   // (pipe_want: the other order)
}

// ---- the queues, under pb.m
static void pq_push(PipeBuild *b, int q) {
    b->state = PB_QUEUED, b->queue = (uint8_t)q, b->next = NULL;
    if (pb.head[q]) pb.tail[q]->next = b;
    else pb.head[q] = b;
    pb.tail[q] = b;
}
static void pq_remove(PipeBuild *b) {
    PipeBuild *prev = NULL;
    for (PipeBuild *q = pb.head[b->queue]; q != b; q = q->next) prev = q;
    if (prev) prev->next = b->next;
    else pb.head[b->queue] = b->next;
    if (pb.tail[b->queue] == b) pb.tail[b->queue] = prev;
}

static __attribute__((noinline)) void stack_touch(void) {
    // The stack is backed as it is reached. The compiler's share now: a growth that finds no memory later ends the app.
    volatile uint8_t deep[2u << 20];
    for (size_t i = 0; i < sizeof deep; i += 4096) deep[i] = 0;
}
static int ahead_step(int me);
static void pb_thread(void *arg) {
    int me = (int)(intptr_t)arg;
    plat_thread_name("pipelines");
    plat_thread_background();
    stack_touch();
    plat_mutex_lock(&pb.m);
    for (;;) {
        PipeBuild *b = NULL;
        for (int q = PQ_MUST; q <= PQ_BOOT && !b; q++) b = pb.head[q];
        RowJob *j = b ? NULL : pb.rows;
        ProgJob *p = b || j ? NULL : pb.progs;
        if (!b && !j && !p) b = pb.head[PQ_BACK];
        if (b) {
            pq_remove(b);
            b->state = PB_BUILDING, b->by = (int8_t)me;
            plat_mutex_unlock(&pb.m);
            pipe_build(b, 1);
            plat_mutex_lock(&pb.m);
        } else if (j) {
            pb.rows = j->next;
            plat_mutex_unlock(&pb.m);
            row_write(j);
            free(j);
            plat_mutex_lock(&pb.m);
        } else if (p) {
            pb.progs = p->next;
            pb.prog_bytes -= p->len;
            plat_mutex_unlock(&pb.m);
            uint8_t code[32], key[32];
            if (gfx_shader_note(p->stage, p->ctl, p->ctl + 0x880, p->len, code) && ahead_program(code, key))
                gfx_shader_packed(key);   // (read from the pack here, not by the draw)
            free(p);
            plat_mutex_lock(&pb.m);
        } else {
            plat_mutex_unlock(&pb.m);
            int made = pb.ahead && ahead_step(me);
            plat_mutex_lock(&pb.m);
            int more = made || pb.rows || pb.progs;
            for (int q = 0; q < PQ_N; q++) more |= pb.head[q] != NULL;
            if (more) continue;
            if (pb.ahead) plat_cond_wait_until(&pb.work, &pb.m, plat_now_ns() + 50000000ull);   // (announced by file reads)
            else plat_cond_wait(&pb.work, &pb.m);
        }
    }
}

// The builder threads, once, before the recipes are read. FF_PIPELINE_THREADS / gfx_pipeline_threads: how many (0: every
// pipeline on the thread that needs it, as before). The default is one, and a second after the boot when the heap has
// room for its compiler's arenas (BUILDER_HEAP; the PS4's heap is 256 MiB, and the boot filled it up to 01.18).
// gfx_pipeline_skip: which draws may be left out until their pipeline exists (draw_can_miss): 0 none, they wait (a dip),
// 1, the default, those of glowing and see-through effects, 2 any object.
#define BUILDER_HEAP (90ull << 20)
static int pb_auto;
static void pb_more(int n) {   // starts n builder threads
    // (stacks as the replay thread's, which ran the compiler until now: reserved, backed as they are reached)
    for (int i = 0; i < n && pb.threads < 8; i++)
        if ((pb.thread[pb.threads] = plat_thread_start(pb_thread, (void *)(intptr_t)pb.threads, "pipelines", 64u << 20)))
            __atomic_add_fetch(&pb.threads, 1, __ATOMIC_RELEASE);
}
static void pb_start(void) {
    plat_mutex_init(&pb.m), plat_mutex_init(&pb.files);
    plat_cond_init(&pb.work), plat_cond_init(&pb.done);
    const char *e = plat_getenv("FF_PIPELINE_THREADS");
    int n = e && *e ? atoi(e) : ff_cfg_int("gfx_pipeline_threads", -1);
    if (n < 0) n = 1, pb_auto = 1;
    e = plat_getenv("FF_PIPELINE_SKIP");
    pb.skip = e && *e ? atoi(e) : ff_cfg_int("gfx_pipeline_skip", SKIP_EFFECTS);
    e = plat_getenv("FF_DIAG_REPLAY");
    if ((e && *e) || pb.skip < 0) pb.skip = SKIP_NONE;   // (a captured frame is drawn whole)
    // gfx_pipeline_ahead: how many pipelines a session may make because the game has loaded their shaders (0: none)
    pb.ahead = n > 0 ? ff_cfg_int("gfx_pipeline_ahead", 1500) : 0;
    if (pb.ahead < 0 || !ahead_init(sizeof((PipelineRecipe *)0)->state)) pb.ahead = 0;
    pb_more(n);
    pb.scan = pb.threads && ff_cfg_on("gfx_pipeline_scan", 1);
    if (!pb.threads) pb.skip = SKIP_NONE, pb.ahead = 0;
    rt_log("vk: %d pipeline builder threads; draws without their pipeline yet: %s", pb.threads,
           pb.skip == SKIP_NONE ? "waited for" : pb.skip == SKIP_EFFECTS ? "effects left out for a moment, else waited for"
           : "left out where the target is drawn anew every frame, else waited for");
}

// The game made a program (its thread; the code may go away with the program, so a copy is hashed)
static uint32_t g_prog_sets;
static uint64_t g_prog_last;   // the serial of the newest one (stored after the count: scan_ahead reads it before)
static void be_program_set(const prog_t *p) {
    if (!pb.threads) return;
    __atomic_add_fetch(&g_prog_sets, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_prog_last, p->serial, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < p->nstage && i < 6; i++) {
        const uint8_t *ctl = p->sd[i].control, *code = (const uint8_t *)(uintptr_t)p->sd[i].data;
        uint32_t st, len;
        if (!ctl || !code || !mem_guest_readable((uintptr_t)ctl, 0x880)) continue;
        memcpy(&st, ctl + 0x714, 4), memcpy(&len, ctl + 0x704, 4);
        int stage = st == 0 ? GFX_STAGE_VS : st == 1 ? GFX_STAGE_FS : st == 5 ? GFX_STAGE_CS : -1;
        if (stage < 0 || !len || __atomic_load_n(&pb.prog_bytes, __ATOMIC_RELAXED) + len > 4u << 20 || !mem_guest_readable((uintptr_t)code, len)) continue;
        ProgJob *j = malloc(sizeof *j + 0x880 + len);
        if (!j) return;
        j->next = NULL, j->stage = stage, j->len = len;
        memcpy(j->ctl, ctl, 0x880), memcpy(j->ctl + 0x880, code, len);
        plat_mutex_lock(&pb.m);
        if (pb.progs) pb.progs_tail->next = j;
        else pb.progs = j;
        pb.progs_tail = j;
        __atomic_fetch_add(&pb.prog_bytes, len, __ATOMIC_RELAXED);
        plat_cond_signal(&pb.work);
        plat_mutex_unlock(&pb.m);
    }
}

// Makes b, or has it made. 1: usable, 0: it cannot be made, -1: not yet (every `how` but PIPE_WAIT)
static int pipe_want(PipeBuild *b, int how) {
    static const uint8_t queue_of[] = {[PIPE_MUST] = PQ_MUST, [PIPE_SKIP] = PQ_NOW, [PIPE_SOON] = PQ_SOON, [PIPE_QUEUE] = PQ_BOOT, [PIPE_BACK] = PQ_BACK};
    int use = (how == PIPE_WAIT || how == PIPE_SKIP) && !warming;
    int first = use && !b->wanted;
    if (first) __atomic_store_n(&b->wanted, 1, __ATOMIC_SEQ_CST);
    int s = __atomic_load_n(&b->state, use ? __ATOMIC_SEQ_CST : __ATOMIC_ACQUIRE);
    if (first && !b->known) pb.first[s]++;
    if (s == PB_READY) {
        if (use && !b->known) pipe_used(b);
        return 1;
    }
    if (s == PB_FAILED) return 0;
    if (how != PIPE_WAIT && pb.threads) {
        int q = queue_of[how];
        plat_mutex_lock(&pb.m);
        if (b->state == PB_QUEUED && q < b->queue) pq_remove(b), pq_push(b, q);
        else if (b->state == PB_PREPARING) pq_push(b, q), plat_cond_signal(&pb.work);
        plat_mutex_unlock(&pb.m);
        return -1;
    }
    // Not begun: made here. Being made: waited for, at this thread's priority, and what a queued submission cannot go
    // without is made here meanwhile.
    uint64_t start = plat_now_ns();
    int raised = -1;
    plat_mutex_lock(&pb.m);
    while (b->state != PB_READY && b->state != PB_FAILED) {
        PipeBuild *mine = NULL;
        if (b->state == PB_QUEUED || b->state == PB_PREPARING) mine = b;
        else if (!warming) mine = pb.head[PQ_MUST];
        if (mine) {
            if (mine->state == PB_QUEUED) pq_remove(mine);
            mine->state = PB_BUILDING, mine->by = -1;
        }
        if (b != mine && b->state == PB_BUILDING && b->by >= 0 && raised < 0 && !warming)
            plat_thread_urgent(pb.thread[raised = b->by], 1);
        if (mine) {
            plat_mutex_unlock(&pb.m);
            pipe_build(mine, 0);
            plat_mutex_lock(&pb.m);
        } else plat_cond_wait(&pb.done, &pb.m);
    }
    if (raised >= 0) plat_thread_urgent(pb.thread[raised], 0);
    plat_mutex_unlock(&pb.m);
    uint64_t ns = plat_now_ns() - start;
    if (!warming) {
        pb.waits++, pb.wait_ns += ns;
        if (ns > pb.wait_max) pb.wait_max = ns;
        if (raised >= 0) __atomic_fetch_add(&ff_perf.pipeline_ns, ns, __ATOMIC_RELAXED);   // (its own builds are in there)
    }
    return b->state == PB_READY;
}

// Omit unused array tails from the hash. Full equality remains mandatory.
static uint64_t gkey_hash(const GKey *k) {
    _Static_assert(offsetof(GKey, attr) % 8 == 0 && sizeof *k->attr % 8 == 0 && sizeof *k->cb % 8 == 0 &&
                       offsetof(GKey, bind) + 17 * sizeof *k->bind + 4 <= sizeof *k, "whole steps of hash_table inside the key");
    return hash_table(k, offsetof(GKey, attr)) ^
           hash_table(k->attr, k->nattr * sizeof *k->attr) * 3 ^
           hash_table((const uint8_t *)k + offsetof(GKey, bind), (k->nbind * sizeof *k->bind + 7) & ~(size_t)7) * 5 ^
           hash_table(k->cb, k->ncolor * sizeof *k->cb) * 7;
}
static GPipe *gpipe_find(const GKey *k, uint64_t h) {
    for (GPipe *p = __atomic_load_n(&g_gpipes[h % 1024], __ATOMIC_ACQUIRE); p; p = p->next)
        if (p->h == h && !memcmp(&p->k, k, sizeof *k)) return p;
    return NULL;
}
// The entry of k, added when there is none (any thread). known: from a recipe. Its state says whether it can be made.
static GPipe *gpipe_entry(const GKey *k, uint64_t h, int quiet, int known) {
    GPipe *gp = gpipe_find(k, h);
    if (gp || !(gp = calloc(1, sizeof *gp))) return gp;
    gp->b.quiet = (uint8_t)quiet, gp->b.known = (uint8_t)known, gp->b.by = -1;
    gp->h = h, gp->k = *k;
    gp->fs_off = binding_span(k->vs) - 1;
    VkDescriptorSetLayoutBinding b[MAX_BINDINGS];
    uint32_t nb;
    int fits = bindings_of(k->vs, VK_SHADER_STAGE_VERTEX_BIT, k->fs, gp->fs_off, b, &nb);
    plat_mutex_lock(&g_pipes_lock);
    GPipe *had = gpipe_find(k, h);
    if (!had) {
        gp->l = fits ? layout_get(b, nb) : NULL;
        gp->b.state = gp->l ? PB_PREPARING : PB_FAILED;   // (a failure is kept too, so it is not retried every draw)
        gp->next = g_gpipes[h % 1024];
        __atomic_store_n(&g_gpipes[h % 1024], gp, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&g_pipes_lock);
    if (had) {
        free(gp);
        return had;
    }
    if (!gp->l) {
        LOG_ONCE("vk: a pipeline's bindings do not fit (%u max)", MAX_BINDINGS);
        __atomic_fetch_add(&g_pipe_fail, 1, __ATOMIC_RELAXED);
    }
    return gp;
}

// The pipeline of k, NULL when it cannot be made or (see how) is not there yet: *later is 1 then. The replay thread's.
static int draw_can_miss(const GKey *k, const int *draw);
#define SKIP_MAX 60u   // presents a draw goes without its pipeline before it waits after all (about 2 s)
#define SKIP_GAP 10u   // ... one pipeline in so many presents: those first missed together would all wait in one frame
static GPipe *gpipe_get(const GKey *k, int how, const int *draw, int *later) {
    static GPipe *last;   // most draws use the pipeline of the draw before (kept for good, and only set once it is usable)
    if (later) *later = 0;
    if (last && !memcmp(&last->k, k, sizeof *k)) return last;
    uint64_t h = gkey_hash(k);
    GPipe *gp = gpipe_find(k, h);
    if (!gp && !(gp = gpipe_entry(k, h, warming, warming))) return NULL;
    int state = __atomic_load_n(&gp->b.state, __ATOMIC_ACQUIRE);
    if (how == PIPE_SKIP && state != PB_READY && state != PB_FAILED) {   // (one that failed must not take the others' turn)
        uint64_t now = st.presents + 1;
        static uint64_t waited;   // the present of the last such wait
        if (!draw_can_miss(k, draw)) how = PIPE_WAIT;
        else if (!gp->b.missed_at) gp->b.missed_at = now;
        else if (now - gp->b.missed_at > SKIP_MAX && now - waited >= SKIP_GAP) waited = now, how = PIPE_WAIT;
    }
    int r = pipe_want(&gp->b, how);
    if (r > 0) return last = gp;
    if (r < 0 && later) *later = 1;
    return r < 0 && how == PIPE_QUEUE ? gp : NULL;
}

// The work of pipe_build, on any thread: reads only gp (its key and layout), its shaders and the device.
static VkResult gpipe_create(GPipe *gp) {
    const GKey *k = &gp->k;
    // vertex outputs for the fragment inputs the vertex stage does not write
    GfxShaderIo vout[32], fin[32];
    uint32_t outs = gfx_shader_outputs(k->vs, vout), need = k->fs ? gfx_shader_inputs(k->fs, fin) : 0;
    for (int i = 0; i < 32; i++)
        if (need >> i & 1 && fin[i].packed) need &= ~(1u << i);
    uint32_t missing = need & ~outs;
    VkShaderModule vm = module_for(k->vs, k->batched ? 4 : k->layered ? 3 : 1, missing, fin);
    VkShaderModule fm = vm && k->fs ? module_for(k->fs, 2, gp->fs_off, NULL) : VK_NULL_HANDLE;
    if (!vm || (k->fs && !fm)) {
        vkDestroyShaderModule(g.dev, vm, NULL);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0,
                                               k->nbind, k->bind, k->nattr, k->attr};
    static const VkPrimitiveTopology classes[3] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 classes[k->topo_class], VK_FALSE};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.depthClampEnable = k->depth_clamp;
    rs.polygonMode = (VkPolygonMode)k->poly_mode;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)k->samples;
    ms.alphaToCoverageEnable = k->a2c;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo bs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE,
                                              VK_LOGIC_OP_COPY, k->ncolor, k->cb, {0, 0, 0, 0}};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                            VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                            VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                            VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                            VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                            VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
                            VK_DYNAMIC_STATE_DEPTH_BOUNDS};   // (last: left out without the depthBounds feature)
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0,
                                           (uint32_t)(sizeof dyn / sizeof *dyn) - (g.feat.depthBounds ? 0 : 1), dyn};
    VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = k->ncolor;
    pr.pColorAttachmentFormats = k->cfmt;
    pr.depthAttachmentFormat = k->dfmt;
    pr.stencilAttachmentFormat = k->sfmt;
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr};
    gci.stageCount = k->fs ? 2 : 1;
    gci.pStages = stages;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vp;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pDepthStencilState = &ds;
    gci.pColorBlendState = &bs;
    gci.pDynamicState = &dy;
    gci.layout = gp->l->pl;
    VkResult r = vkCreateGraphicsPipelines(g.dev, VK_NULL_HANDLE, 1, &gci, NULL, &gp->p);
    vkDestroyShaderModule(g.dev, vm, NULL);
    vkDestroyShaderModule(g.dev, fm, NULL);
    if (r != VK_SUCCESS) {
        gp->p = VK_NULL_HANDLE;
        rt_log("vk: vkCreateGraphicsPipelines failed (%d) for vs %02x%02x%02x%02x fs %02x%02x%02x%02x", (int)r,
               gfx_shader_key(k->vs)[0], gfx_shader_key(k->vs)[1], gfx_shader_key(k->vs)[2], gfx_shader_key(k->vs)[3],
               k->fs ? gfx_shader_key(k->fs)[0] : 0, k->fs ? gfx_shader_key(k->fs)[1] : 0,
               k->fs ? gfx_shader_key(k->fs)[2] : 0, k->fs ? gfx_shader_key(k->fs)[3] : 0);
    }
    return r;
}

// Whether this draw may be left out while its pipeline is being built. Something then appears a few frames late (after
// SKIP_MAX presents it waits, but only one pipeline in SKIP_GAP presents); everything whose result outlives the frame, or that the picture needs, waits instead.
// SKIP_EFFECTS: particles and other glowing or see-through surfaces, which UE's translucent pass draws over the scene:
// blended, tested against the depth but not written to it, and with the alpha of that pass (source x 0, destination x
// 1 - source alpha). Lights, decals, fog and post processing blend otherwise and wait; so does all that is opaque.
// SKIP_ANY: any object with a depth test in a colour pass, except rectangles and full-screen triangles.
// In both cases not:
//  - depth-only draws (shadow maps, kept over frames by the game; the depth pass) and layered ones (volumes, cubes)
//  - targets not drawn anew in each of the last presents (captures, atlases, tables made once)
//  - anything without a depth test (the menus)
//  - shaders that write storage, and frames being captured
#define SKIP_RUN 8   // presents in a row a target was rendered in
static int key_is_effect(const GKey *k) {
    const VkPipelineColorBlendAttachmentState *c = &k->cb[0];
    return k->fs && k->ncolor == 1 && k->topo_class == 2 && k->dfmt != VK_FORMAT_UNDEFINED && !k->layered && !k->batched &&
           S.ds.dt && !S.ds.dw && c->blendEnable && c->srcAlphaBlendFactor == VK_BLEND_FACTOR_ZERO &&
           c->dstAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
}
static int draw_can_miss(const GKey *k, const int *draw) {   // draw: indexed, count, instances
    int indexed = draw[0], count = draw[1], instances = draw[2];
    if (!pb.threads || !pb.skip || dg_rec || !k->fs || !k->ncolor || k->layered || k->batched) return 0;
    if (pb.skip == SKIP_EFFECTS) {
        if (!key_is_effect(k)) return 0;
    } else if (!indexed || k->topo_class != 2 || k->dfmt == VK_FORMAT_UNDEFINED || !S.ds.dt || (count <= 6 && instances <= 1)) return 0;
    int targets = 0;
    for (int i = 0; i < S.ncolor; i++) {
        if (!S.ct[i]) continue;
        if (S.ct[i]->rt_run < SKIP_RUN) return 0;
        targets++;
    }
    if (!targets) return 0;
    const GfxShader *sh[2] = {k->vs, k->fs};
    for (int j = 0; j < 2; j++) {
        const GfxShaderRes *r;
        int n = gfx_shader_resources(sh[j], GFX_RES_SSBO, &r);
        for (int i = 0; i < n; i++) if (r[i].flags & 1) return 0;
        n = gfx_shader_resources(sh[j], GFX_RES_IMG, &r);
        for (int i = 0; i < n; i++) if (r[i].flags & 4) return 0;
    }
    return 1;
}

static int origin_upper_left(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = plat_getenv("FF_GFX_VP_FLIP");
        v = e ? atoi(e) != 0 : nvn_window_origin_upper_left();
    }
    return v;
}

// Sorted Niagara billboards. The guest sorter can retain stale IDs, including
// values above the per-component stride. Reject those before they index a
// neighbouring component, and preserve the order of the surviving sprites.
// Captures 21-23 also contain repeated IDs and unwritten float records.
#define SPRITE_ROWS 65536u
static uint32_t sprite_ids[SPRITE_ROWS];
static uint8_t sprite_seen[SPRITE_ROWS/8];
static int checked_sprites(const GfxShader *vs, const GfxShader *fs, int count, int first,
                           int instances, uint32_t *replace, uint32_t *words) {
    if (!fs || count != 6 || first || instances < 1 || S.ncolor != 1 ||
        memcmp(gfx_shader_key(vs),"\x2c\x5d\xea\xe6\x3e\x4a\xbb\x94",8) ||
        memcmp(gfx_shader_key(fs),"\x63\xc9\xf0\xbd\xaa\x91\x42\x4b",8)) return instances;
    static int enabled = -1;
    if (enabled < 0) enabled = ff_cfg_on("gfx_sprite_bounds",1);
    if (!enabled) return instances;
    const p_bind_buf *layout = &S.ubo[0][3], *limits = &S.ubo[0][4];
    if (layout->size < 176 || limits->size < 20) return instances;
    uint32_t fields[8], params[5];
    const uint8_t *src = cpu_src(layout->addr + 144, sizeof fields);
    if (!src) return instances;
    memcpy(fields, src, sizeof fields);
    src = cpu_src(limits->addr, sizeof params);
    if (!src) return instances;
    memcpy(params, src, sizeof params);
    const uint32_t expected[] = {27,30,40,35,~0u,~0u,38,33};
    if (memcmp(fields,expected,sizeof fields)) return instances;
    uint32_t stride = params[1], start = params[4];
    uint32_t tid = S.tex[0][5] & 0xfffff;
    const TexReg *sort = tex_reg(tid), *data = tex_reg(S.tex[0][3] & 0xfffff);
    if (!sort || !data || sort->t.d.target != NVN_TEXTURE_TARGET_BUFFER ||
        data->t.d.target != NVN_TEXTURE_TARGET_BUFFER || sort->t.d.format != 0xb || data->t.d.format != 0xa ||
        !stride || stride > SPRITE_ROWS || data->t.d.width < 43u*stride ||
        start >= (uint32_t)sort->t.d.width || start >= SPRITE_ROWS) return instances;
    uint32_t n = (uint32_t)sort->t.d.width - start;
    if (n > SPRITE_ROWS-start) n = SPRITE_ROWS-start;
    if (n > (uint32_t)instances) n = instances;
    const uint8_t *ids = cpu_src((uintptr_t)sort->t.mem + 4ull*start, 4ull*n);
    const uint8_t *rows = cpu_src((uintptr_t)data->t.mem + 4ull*27*stride, 4ull*16*stride);
    if (!ids || !rows) return instances;
    memset(sprite_seen,0,(stride+7)/8);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id;
        memcpy(&id,ids+4*i,4);
        if (id >= stride || (sprite_seen[id/8] & (1u<<(id%8)))) continue;
        sprite_seen[id/8] |= 1u<<(id%8);
        // Reject NaN, Inf and nonphysical attribute magnitudes (including
        // 0xeaeaeaea). Integer comparisons also work under fast-math.
        int valid = 1;
        uint32_t populated = 0;
        for (uint32_t j = 0; j < 16; j++) {
            uint32_t bits;
            memcpy(&bits,rows+4*(j*stride+id),4);
            populated |= bits & 0x7fffffffu;
            if ((bits & 0x7fffffffu) > 0x4b800000u) { valid = 0; break; }
        }
        if (valid && populated) sprite_ids[start + kept++] = id;
    }
    ff_perf.sprite_seen += instances;
    ff_perf.sprite_kept += kept;
    if (kept == (uint32_t)instances) return instances;
    LOG_ONCE("vk: filtered smoke list (%u of %d valid, stride %u)", kept, instances, stride);
    // The valid draw indexes only the written suffix.
    memset(sprite_ids, 0, start * sizeof *sprite_ids);
    *replace = tid;
    *words = start + kept;
    return (int)kept;
}

static int vb_whole_on(void) {
    static int v = -1;
    if (v < 0) v = ff_cfg_on("gfx_vb_whole", 1);
    return v;
}

// The vertices an indexed draw with unconverted indices reaches: [0, *hi). Reads every index, so it runs only when a
// staged stream's size depends on it (stream_whole), once per index range and run. 0: the indices cannot be read.
static int index_range(uint64_t ibuf, int count, int isz, int base_vertex, uint32_t *hi) {
    uint64_t bytes = (uint64_t)count * isz;
    SReuse *e = sr_index(ibuf, bytes, isz);
    uint32_t end = e ? e->end : 0;
    if (!end) {
        const uint8_t *src = cpu_src(ibuf, bytes);
        if (!src) return 0;
        if (isz == 2) {   // (a separate max reduction: SIMD)
            const uint16_t *idx = (const uint16_t *)src;
            uint16_t max = 0;
            for (int i = 0; i < count; i++) if (idx[i] > max) max = idx[i];
            end = (uint32_t)max + 1;
        } else {
            const uint32_t *idx = (const uint32_t *)src;
            for (int i = 0; i < count; i++) if (idx[i] + 1 > end) end = idx[i] + 1;
        }
        ff_perf.index_scans++;
        if ((e = sr_index(ibuf, bytes, isz))) e->end = end;   // (looked up again: cpu_src may have emptied the table)
    }
    int64_t bhi = (int64_t)end + base_vertex;
    *hi = (uint32_t)(bhi > 0 ? bhi : 0);
    return 1;
}
// The staging of vertex stream b takes the whole bound buffer whatever part of it the draw reads (the rules of the
// stream loop in draw_real: small enough for gfx_vb_whole, and nothing of it pending in recorded GPU work).
static int stream_whole(uint32_t b) {
    uint64_t have = S.vb[b].size;
    return have && have <= (256u << 10) && vb_whole_on() && !rs_hit(&g_hw, S.vb[b].address, have) &&
           guest_src(S.vb[b].address, have);
}

// A draw with the game's shaders: 1 drawn, 0 skipped (counted), -1 fall back to the debug shaders (counted).
// The pipeline key of a draw with the state S (the formats of its pass included); depth, stencil: what its target has
static void key_form(GKey *k, const GfxShader *vs, const GfxShader *fs, int cls, int depth, int stencil) {
    memset(k, 0, sizeof *k);
    k->vs = vs, k->fs = fs;
    k->layered = S.gs && S.layered;
    k->ncolor = (uint32_t)S.ncolor;
    for (int i = 0; i < S.ncolor; i++) k->cfmt[i] = S.cfmt[i];
    k->dfmt = depth ? S.dfmt : VK_FORMAT_UNDEFINED;
    k->sfmt = stencil ? S.dfmt : VK_FORMAT_UNDEFINED;
    k->samples = (uint32_t)(S.samples > 1 ? S.samples : 1);
    k->topo_class = (uint32_t)cls;
    k->poly_mode = g.feat.fillModeNonSolid && S.poly.mode <= 2 ? 2 - S.poly.mode : VK_POLYGON_MODE_FILL;
    k->depth_clamp = S.depth_clamp && g.feat.depthClamp;
    k->a2c = S.ms.a2c != 0;
    if (S.color.alpha_func != NVN_ALPHA_FUNC_ALWAYS && S.color.alpha_func != 0)
        LOG_ONCE("vk: alpha test (func %d) is not applied (first)", S.color.alpha_func);
    if (S.color.logic_op != NVN_LOGIC_OP_COPY) LOG_ONCE("vk: logic op %d is not applied (first)", S.color.logic_op);
    for (int i = 0; i < S.ncolor; i++) {
        VkPipelineColorBlendAttachmentState *c = &k->cb[i];
        c->colorWriteMask = S.cfmt[i] == VK_FORMAT_UNDEFINED ? 0 : (S.chmask.mask >> (4 * i)) & 0xf;
        int blendable = S.cfmt[i] != VK_FORMAT_UNDEFINED && !is_int_format(S.cfmt[i]);
        if ((S.color.blend_en >> i & 1) && blendable) {
            const blend_st *b = &S.blend[i];
            c->blendEnable = VK_TRUE;
            c->srcColorBlendFactor = blend_factor(b->src_rgb), c->dstColorBlendFactor = blend_factor(b->dst_rgb);
            c->srcAlphaBlendFactor = blend_factor(b->src_a), c->dstAlphaBlendFactor = blend_factor(b->dst_a);
            c->colorBlendOp = blend_op(b->eq_rgb), c->alphaBlendOp = blend_op(b->eq_a);
            if (!g.feat.dualSrcBlend &&
                (c->srcColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR || c->dstColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR))
                c->blendEnable = VK_FALSE;
        }
    }
    // vertex input: the Locations the shader reads
    GfxShaderIo vin[32];
    uint32_t used = gfx_shader_inputs(vs, vin), streams = 0;
    int zero = 0;
    for (int l = 0; l < 32; l++) {
        if (!(used >> l & 1)) continue;
        VkVertexInputAttributeDescription *a = &k->attr[k->nattr++];
        va_st va = {0};
        if (l < 16) memcpy(&va, &S.va[l], sizeof va);
        VkFormat f = va.fmt ? vk_vertex_format((int)va.fmt, NULL) : VK_FORMAT_UNDEFINED;
        if (f != VK_FORMAT_UNDEFINED && va.stream < 16) {
            *a = (VkVertexInputAttributeDescription){(uint32_t)l, va.stream, f, va.offset};
            streams |= 1u << va.stream;
        } else {
            VkFormat zf = vin[l].type == GFX_TYPE_UINT ? VK_FORMAT_R32_UINT : vin[l].type == GFX_TYPE_SINT ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_SFLOAT;
            *a = (VkVertexInputAttributeDescription){(uint32_t)l, ZERO_BINDING, zf, 0};
            zero = 1;
        }
    }
    for (uint32_t b = 0; b < 16; b++) {
        if (!(streams >> b & 1)) continue;
        if (S.vs[b].divisor > 1) LOG_ONCE("vk: instance divisor %u treated as 1", S.vs[b].divisor);
        k->bind[k->nbind++] = (VkVertexInputBindingDescription){b, 0, S.vs[b].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    }
    if (zero) k->bind[k->nbind++] = (VkVertexInputBindingDescription){ZERO_BINDING, 0, VK_VERTEX_INPUT_RATE_VERTEX};
}

static int draw_real(int indexed, int prim, int first, int count, int base_vertex, int instances, int base_instance,
                     int itype, uint64_t ibuf) {
    int unbound;
    if (!S.sh[0].ctl) return fallback(FB_NO_PROGRAM);
    VkPrimitiveTopology topo;
    int cls;
    if (!topology(prim, &topo, &cls)) return fallback(FB_PRIM);
    uint8_t lost_key[32];
    const GfxShader *vs = stage_shader(0, &unbound);
    if (!vs) {
        gfx_shader_missed(lost_key);   // (not a fragment shader's)
        return fallback(FB_XLATE);
    }
    const GfxShader *fs = NULL;
    int lost = 0;   // its fragment shader is missing for the first time: the pipeline is recorded, the draw left out
    if (S.sh[1].ctl) {
        if (!begin_rendering()) { st.skip_no_rt++; return 0; }   // the colour formats are fragment answers
        fs = stage_shader(1, &unbound);
        lost = !fs && gfx_shader_missed(lost_key);
        if (!fs && !lost) return fallback(FB_XLATE);
    }
    if (!begin_rendering()) { st.skip_no_rt++; return 0; }
    if (S.gs && S.layer_cap && !S.layered) {   // a geometry stage's draw into a 3D / array target: a layered pass
        end_rendering();
        if (!begin_rendering()) { st.skip_no_rt++; return 0; }
        if (!S.layered)
            LOG_ONCE("vk: a geometry stage's draw into a 3D / array target is not layered (first: view %d set_layers %d "
                     "target %d min_layer %u nlayers %u; %d instances)", S.rt.has_cview[0], S.rt.cview[0].set_layers,
                     S.rt.cview[0].set_target ? S.rt.cview[0].target : -1, S.rt.cview[0].min_layer, S.rt.cview[0].nlayers,
                     instances);
    }
    VkRect2D sc = scissor_rect();
    if (!lost && (!sc.extent.width || !sc.extent.height)) { ff_perf.clipped_draws++; return 0; }
    uint32_t sprite_tex = 0, sprite_words = 0;
    if (indexed && !lost) {
        instances = checked_sprites(vs, fs, count, base_instance, instances, &sprite_tex, &sprite_words);
        if (!instances) { ff_perf.empty_draws++; return 0; }
    }
    // pipeline key, as the last draw's unless something it is made of changed since (five draws of six keep it)
    static struct {
        GKey k;
        uint64_t rev;          // g_key_rev it was made at
        uint32_t attr_end[16];
        GPipe *gp;             // its pipeline (not batched), once there was one
    } kept;
#define k kept.k
    uint32_t layered = S.gs && S.layered;
    k.batched = 0;
    if (kept.rev != g_key_rev || k.vs != vs || k.fs != fs || k.topo_class != (uint32_t)cls || k.layered != layered) {
        key_form(&k, vs, fs, cls, S.dt && S.dt->tf.depth, S.dt && S.dt->tf.stencil);
        kept.rev = g_key_rev, kept.gp = NULL;
        memset(kept.attr_end, 0, sizeof kept.attr_end);
        for (uint32_t i = 0; i < k.nattr; i++)
            if (k.attr[i].binding < 16 && k.attr[i].offset + 16 > kept.attr_end[k.attr[i].binding])
                kept.attr_end[k.attr[i].binding] = k.attr[i].offset + 16;
    }
    const uint32_t *attr_end = kept.attr_end;
    if (lost) {
        pipeline_note(&k, NULL, lost_key);
        return fallback(FB_XLATE);
    }
    const op_hdr *range_end = NULL;
    int ranges = depth_ranges(&k, count, &range_end);
    if (ranges) {
        const p_draw_idx *tail = nvn_op_payload(range_end);
        count = (int)((tail->ibuf - ibuf) / 2) + tail->count;
    }
    int batch = ranges ? 0 : depth_instances(&k);
    k.batched = batch != 0;
    int later = 0, draw[3] = {indexed, count, instances};
    GPipe *gp = !batch && kept.gp ? kept.gp : gpipe_get(&k, pb.skip ? PIPE_SKIP : PIPE_WAIT, draw, &later);
    if (batch && !gp) {
        k.batched = 0;
        batch = 0;
        gp = gpipe_get(&k, PIPE_WAIT, NULL, NULL);
    }
    if (later) { ff_perf.pipeline_skips++; return 0; }
    if (batch) instances = depth_batch.n = batch;
    if (!gp) return fallback(FB_PIPELINE);
    if (!k.batched) kept.gp = gp;
    // vertex streams that are placed memory are bound in place (from the stream's address to the end of its range);
    // the others are staged, and need the range of vertices the draw reads
    VkBuffer vbufs[17];
    VkDeviceSize voffs[17], vstrides[17];
    uint32_t staged_streams = 0;
    for (uint32_t i = 0; i < k.nbind; i++) {
        uint32_t b = k.bind[i].binding;
        if (b == ZERO_BINDING) continue;
        uint64_t addr = S.vb[b].address, have = S.vb[b].size, left = g_direct ? placed_left(addr) : 0;
        if (left && addr % 4 == 0) {   // (attribute addresses keep their component alignment)
            uint64_t n = have && have < left ? have : left;
            placed_buf(addr, n, &vbufs[b], &voffs[b]);
            vstrides[b] = S.vs[b].stride;
            rs_add(&g_hr, addr, n);
            g_pl_direct++;
        } else {
            staged_streams |= 1u << b;
        }
    }
    // indices: placed 16- and 32-bit ones in place when the restart index is the type's all-ones value (or restart is
    // off) and no stream needs the vertex range; else read on the CPU into 16-bit (8-bit indices: the PS4 has no
    // uint8 index type) or 32-bit staging, restart indices mapped to all-ones
    uint32_t hi = (uint32_t)first + (uint32_t)count;
    int hi_isz = 0;   // not 0: hi is not known yet, index_range finds it
    VkBuffer ib = VK_NULL_HANDLE;
    uint64_t ioff = 0;
    VkIndexType ivk = VK_INDEX_TYPE_UINT32;
    int restart = S.restart.enable && (topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                                       topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN);
    if (indexed) {
        int isz = itype == NVN_INDEX_TYPE_UNSIGNED_BYTE ? 1 : itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4;
        uint64_t ibytes = (uint64_t)count * isz;
        uint32_t ones = isz == 2 ? 0xffffu : 0xffffffffu;
        if (g_direct && isz > 1 && !staged_streams && (!restart || S.restart.index == ones) && ibuf % (uint64_t)isz == 0 &&
            placed_buf(ibuf, ibytes, &ib, &ioff)) {
            ivk = isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            rs_add(&g_hr, ibuf, ibytes);
            g_pl_direct++;
        } else {
            // Reuse byte-identical indices with their pre-base-vertex range.
            // sr_written and sr_clear handle overlapping writes and submission boundaries.
            int raw = !restart && isz > 1 && ibuf % isz == 0;
            if (raw && isz == 2) ivk = VK_INDEX_TYPE_UINT16;
            uint32_t end;
            if (raw && sr_lookup(ibuf, ibytes, isz, &ib, &ioff, isz, &end)) {
                ff_perf.index_hits++;
                hi_isz = isz;
            } else {
                const uint8_t *src = cpu_src(ibuf, ibytes);
                if (!src) { st.skip_mem++; return 0; }
                hi = 0;
                if (raw) {
                    // No restart remapping: the bytes as they are.
                    uint8_t *to = stage_try(ibytes, 16, &ib, &ioff);
                    if (!to) { st.skip_mem++; return 0; }
                    cj_copy(to, src, ibytes);
                    hi_isz = isz;
                    if (isz == 2 && ranges) {
                        // Cache each section of a combined depth draw as well.
                        // Later material passes bind the individual sections.
                        const op_hdr *part = depth_batch.start;
                        int pos = 0;
                        for (int j = 0; j <= ranges; ++j) {
                            int len = ((const p_draw_idx *)nvn_op_payload(part))->count, slot = g_nsr;
                            sr_add(ibuf + pos*2ull, len*2ull, ib, ioff + pos*2ull);
                            if (g_nsr > slot) g_sr[slot].isz = 2;
                            if (j < ranges) part = nvn_op_next(part);
                            pos += len;
                        }
                    }
                    int before = g_nsr;
                    sr_add(ibuf, ibytes, ib, ioff);
                    if (g_nsr > before) g_sr[before].isz = isz;
                } else if (isz == 1 || (isz == 2 && (!restart || S.restart.index == 0xffff))) {   // (no real index is all-ones)
                    uint16_t *idx = (uint16_t *)stage_try((uint64_t)count * 2, 16, &ib, &ioff);
                    if (!idx) { st.skip_mem++; return 0; }
                    ivk = VK_INDEX_TYPE_UINT16;
                    for (int i = 0; i < count; i++) {
                        uint32_t x = isz == 1 ? src[i] : ((const uint16_t *)src)[i];
                        if (restart && x == S.restart.index) { idx[i] = 0xffff; continue; }
                        idx[i] = (uint16_t)x;
                        if (x + 1 > hi) hi = x + 1;
                    }
                } else {
                    uint32_t *idx = (uint32_t *)stage_try((uint64_t)count * 4, 16, &ib, &ioff);
                    if (!idx) { st.skip_mem++; return 0; }
                    for (int i = 0; i < count; i++) {
                        uint32_t x = isz == 2 ? ((const uint16_t *)src)[i] : ((const uint32_t *)src)[i];
                        if (restart && x == S.restart.index) { idx[i] = UINT32_MAX; continue; }
                        idx[i] = x;
                        if (x + 1 > hi) hi = x + 1;
                    }
                }
            }
            if (!hi_isz) {
                int64_t bhi = (int64_t)hi + base_vertex;
                hi = (uint32_t)(bhi > 0 ? bhi : 0);
            }
            if (placed_left(ibuf)) g_pl_staged++;
        }
    }
    // staged vertex streams: [0, the last vertex or instance read) of each, copied
    uint32_t nvb = 0, firstb = 0;
    for (uint32_t i = 0; i < k.nbind; i++) {
        uint32_t b = k.bind[i].binding;
        VkBuffer buf;
        uint64_t off;
        if (b == ZERO_BINDING) {
            uint8_t *p = stage(16, &buf, &off);
            memset(p, 0, 16);
            vbufs[b] = buf, voffs[b] = off, vstrides[b] = 0;
        } else if (staged_streams >> b & 1) {
            int per_inst = k.bind[i].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE, whole = 0;
            uint64_t stride = S.vs[b].stride;
            if (hi_isz && stride && !per_inst && !(whole = stream_whole(b))) {
                if (!index_range(ibuf, count, hi_isz, base_vertex, &hi)) { st.skip_mem++; return 0; }
                hi_isz = 0;
            }
            uint64_t rows = per_inst ? (uint64_t)base_instance + (uint64_t)instances : hi;
            uint64_t need = stride ? rows * stride + attr_end[b] : attr_end[b], have = S.vb[b].size;
            if (whole || (have && need > have)) need = have;
            // FF (replay speed, gfx_vb_whole, default on): the whole bound buffer once per run when it is not much
            // more than this draw reads (the sections of a mesh read growing prefixes of one buffer: each was staged
            // again), unless shaders of the run write part of it (a CPU read of that waits for the GPU)
            int whole_miss = 0;
            if (need && have > need && vb_whole_on()) {
                // Both paths below prefer the full range. Avoid a second lookup
                // of the same key when the first one misses.
                if (sr_find(S.vb[b].address, have, 16, &buf, &off)) {
                    vbufs[b] = buf, voffs[b] = off, vstrides[b] = stride;
                    continue;
                }
                if ((have <= 2 * need || have - need <= (256u << 10)) && !rs_hit(&g_hw, S.vb[b].address, have) &&
                    guest_src(S.vb[b].address, have))
                    need = have, whole_miss = 1;
            }
            if (need && !whole_miss && sr_find(S.vb[b].address, need, 16, &buf, &off)) {
                vbufs[b] = buf, voffs[b] = off, vstrides[b] = stride;
                continue;
            }
            const uint8_t *src = need ? cpu_src(S.vb[b].address, need) : NULL;
            if (!src) { st.skip_mem++; return 0; }
            uint8_t *p = stage_try(need, 16, &buf, &off);
            if (!p) { st.skip_mem++; return 0; }
            cj_copy(p, src, need);
            sr_add(S.vb[b].address, need, buf, off);
            vbufs[b] = buf, voffs[b] = off, vstrides[b] = stride;
            if (placed_left(S.vb[b].address)) g_pl_staged++;
        }
    }
    (void)firstb, (void)nvb;
    // descriptors
    Binds *B = binds_begin();
    B->base_instance = (uint32_t)base_instance;
    {
        float vw = S.has_vp && S.vp[2] > 0 ? S.vp[2] : (float)S.pass_w, vh = S.has_vp && S.vp[3] > 0 ? S.vp[3] : (float)S.pass_h;
        binds_buffer(B, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, support_bank(vw, vh, S.point_size > 0 ? S.point_size : 1.0f));
    }
    if (sprite_words) {
        // Private per-draw copy. Leave the shared GPU sort buffer untouched.
        VkBuffer buf;
        uint64_t offset, bytes = 4ull * sprite_words;
        uint8_t *dst = stage_al(bytes, g.props.limits.minTexelBufferOffsetAlignment, &buf, &offset);
        memcpy(dst,sprite_ids,bytes);
        VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, buf, VK_FORMAT_R32_UINT, offset, bytes};
        VkBufferView view = bview_new(&ci);
        if (!view) return fallback(FB_RESOURCE);
        B->tv_id[0] = sprite_tex << 1;
        B->tv[0] = view;
        B->ntv = 1;
    }
    stage_binds(vs, NVN_SHADER_STAGE_VERTEX, 0, 0, B);
    if (fs) stage_binds(fs, NVN_SHADER_STAGE_FRAGMENT, 1, gp->fs_off, B);
    if (B->bad) {
        return fallback(FB_RESOURCE);
    }
    // An unresolved sampler in a blended effect can lose its opacity mask.
    // Report each shader once. Null resources may be intentional, so retain the draw.
    if (B->missing_fs && fs && S.color.blend_en && !S.ds.dw) {
        static const GfxShader *seen[64];
        static unsigned used;
        unsigned i = 0;
        while (i < used && seen[i] != fs) i++;
        if (i == used && used < 64) {
            seen[used++] = fs;
            const uint8_t *id = gfx_shader_key(fs);
            rt_log("vk: blended draw with missing image frame %llu fs %02x%02x%02x%02x slots %#x count %d instances %d blend %d/%d",
                   (unsigned long long)st.presents, id[0], id[1], id[2], id[3], B->missing_fs, count, instances,
                   (int)S.blend[0].src_rgb, (int)S.blend[0].dst_rgb);
        }
    }
    int flush = B->flush, direct_write = B->direct_write, npool = B->npool;
    if (pd_frame_on()) {   // FF_GFX_PASS_DUMP: each draw of the frame
        const uint8_t *vk_ = gfx_shader_key(vs), *fk = fs ? gfx_shader_key(fs) : NULL;
        rt_log("vk: pass dump draw %llu: vs %02x%02x%02x%02x fs %02x%02x%02x%02x %s count %d inst %d base_v %d prim %d "
               "depth t%d w%d f%d cull %d stencil %d colour %d mask %#x blend %#x pool arrays %d",
               (unsigned long long)g_pass_draws, vk_[0], vk_[1], vk_[2], vk_[3], fk ? fk[0] : 0, fk ? fk[1] : 0,
               fk ? fk[2] : 0, fk ? fk[3] : 0, indexed ? "indexed" : "arrays", count, instances, base_vertex, prim,
               S.ds.dt, S.ds.dw, S.ds.df, S.poly.cull, S.ds.st, S.ncolor, S.chmask.mask, S.color.blend_en, npool);
    }
    if (dg_on && dg_draw(vs, fs, indexed, count, instances, prim)) return 1;   // diag: hidden by the draw inspector
    // record (FF: state the command buffer already has is not set again, cmd_state_on)
    if (!S.rendering && !begin_rendering()) { st.skip_no_rt++; return 0; }   // a texel view's staging never ends a pass
    int keep = cmd_state_on() && D.valid;
    if (!keep || D.pipe != gp->p) {
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp->p);
        ff_perf.pipe_binds++;
        D.pipe = gp->p;
        D.vb_valid = 0;   // (the vertex buffers go again: lavapipe's strides, above)
    }
    dset_bind(gp->l, B, VK_PIPELINE_BIND_POINT_GRAPHICS, !keep);
    float x = 0, y = 0, w = (float)S.pass_w, h = (float)S.pass_h;
    if (S.has_vp && S.vp[2] > 0 && S.vp[3] > 0) x = S.vp[0], y = S.vp[1], w = S.vp[2], h = S.vp[3];
    VkViewport vpt = origin_upper_left() ? (VkViewport){x, y + h, w, -h, S.depth_range[0], S.depth_range[1]}
                                         : (VkViewport){x, y, w, h, S.depth_range[0], S.depth_range[1]};
    if (vpt.minDepth < 0 || vpt.minDepth > 1 || vpt.maxDepth < 0 || vpt.maxDepth > 1) {
        LOG_ONCE("vk: depth range %g..%g clamped to 0..1", vpt.minDepth, vpt.maxDepth);
        vpt.minDepth = vpt.minDepth < 0 ? 0 : vpt.minDepth > 1 ? 1 : vpt.minDepth;
        vpt.maxDepth = vpt.maxDepth < 0 ? 0 : vpt.maxDepth > 1 ? 1 : vpt.maxDepth;
    }
    if (DYN_NEW(keep, vp, vpt)) vkCmdSetViewport(g_cb, 0, 1, &vpt);
    // (from here on every piece of state is set or known: later draws may keep what this one leaves)
    if (DYN_NEW(keep, sc, sc)) vkCmdSetScissor(g_cb, 0, 1, &sc);
    int i_topo = (int)topo, i_restart = restart;
    if (DYN_NEW(keep, topo, i_topo)) vkCmdSetPrimitiveTopology(g_cb, topo);
    if (DYN_NEW(keep, restart, i_restart)) vkCmdSetPrimitiveRestartEnable(g_cb, restart);
    static const VkCullModeFlags cull[4] = {VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT, VK_CULL_MODE_FRONT_AND_BACK};
    int i_cull = (int)cull[S.poly.cull & 3];
    int i_front = S.poly.front == NVN_FRONT_FACE_CW ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    if (DYN_NEW(keep, cull, i_cull)) vkCmdSetCullMode(g_cb, (VkCullModeFlags)i_cull);
    if (DYN_NEW(keep, front, i_front)) vkCmdSetFrontFace(g_cb, (VkFrontFace)i_front);
    int has_d = k.dfmt != VK_FORMAT_UNDEFINED, has_s = k.sfmt != VK_FORMAT_UNDEFINED;
    int i_dt = has_d && S.ds.dt, i_dw = has_d && S.ds.dw, i_dcmp = (int)nvn_compare(S.ds.df);
    // FF GPU sprites have distinct motion-vector and material vertex programs.
    // Capture 017 shows velocity coverage where the material writes no colour.
    // Let the material own depth for these pairs, preserving depth tests and motion.
    if (i_dt && fs && indexed && S.ds.df == 7 && !S.color.blend_en && (count == 6 || count == 144)) {
        static int policy = -1;
        if (policy < 0) policy = ff_cfg_on("gfx_particle_depth", 1);
        if (policy) {
            const uint8_t *v = gfx_shader_key(vs), *f = gfx_shader_key(fs);
            if (S.ncolor == 1 && i_dw && !S.ds.st &&
                ((count == 6 && !memcmp(v, "\xc5\x79\xcc\x79\x02\x9d\x38\x0b", 8) &&
                  (!memcmp(f, "\x89\x05\x38\x71", 4) || !memcmp(f, "\x84\x9c\x97\x41", 4))) ||
                 (count == 144 && !memcmp(v, "\x53\xde\x65\xdb\x23\xb1\x65\x5e", 8) &&
                  !memcmp(f, "\x89\x05\x38\x71", 4)))) {
                i_dw = 0;
                LOG_ONCE("vk: particle depth deferred to material coverage");
            } else if (S.ncolor == 6 && !i_dw && S.ds.st &&
                ((count == 6 && !memcmp(v, "\x25\xa6\x1b\x13\x7d\xdc\x2b\x60", 8) &&
                  !memcmp(f, "\xe0\x6d\x64\x5a", 4)) ||
                 (count == 6 && !memcmp(v, "\x3c\xe7\x4f\x7a\xbe\xbc\x6a\xf4", 8) &&
                  !memcmp(f, "\x18\x72\x97\x90", 4)) ||
                 (count == 144 && !memcmp(v, "\x4d\x7d\xb5\x2b\xac\xbe\x64\xee", 8) &&
                  !memcmp(f, "\x18\xa6\xc3\x63", 4)))) {
                i_dw = 1;
                LOG_ONCE("vk: particle material depth active");
            }
        }
    }
    if (DYN_NEW(keep, dt, i_dt)) vkCmdSetDepthTestEnable(g_cb, i_dt);
    if (DYN_NEW(keep, dw, i_dw)) vkCmdSetDepthWriteEnable(g_cb, i_dw);
    if (DYN_NEW(keep, dcmp, i_dcmp)) vkCmdSetDepthCompareOp(g_cb, (VkCompareOp)i_dcmp);
    // FF: the depth-bounds test (nvnCommandBufferSetDepthBounds; UE5 limits passes to the sky or a light's depth range
    // with it). Vulkan wants the range inside [0, 1].
    int dbt = has_d && S.dbounds_en && g.feat.depthBounds;
    if (DYN_NEW(keep, dbt, dbt)) vkCmdSetDepthBoundsTestEnable(g_cb, dbt);
    if (g.feat.depthBounds) {
        float lo = S.dbounds[0] < 0 ? 0 : S.dbounds[0] > 1 ? 1 : S.dbounds[0];
        float hi = S.dbounds[1] < lo ? lo : S.dbounds[1] > 1 ? 1 : S.dbounds[1];
        float dbv[2] = {dbt ? lo : 0.0f, dbt ? hi : 1.0f};
        if (DYN_NEW(keep, db, dbv)) vkCmdSetDepthBounds(g_cb, dbv[0], dbv[1]);
    }
    int i_st = has_s && S.ds.st;
    if (DYN_NEW(keep, st, i_st)) vkCmdSetStencilTestEnable(g_cb, i_st);
    uint32_t sop[2][4] = {{stencil_op(S.ds.fail_f), stencil_op(S.ds.zpass_f), stencil_op(S.ds.zfail_f), nvn_compare(S.ds.sf_f)},
                          {stencil_op(S.ds.fail_b), stencil_op(S.ds.zpass_b), stencil_op(S.ds.zfail_b), nvn_compare(S.ds.sf_b)}};
    if (DYN_NEW(keep, sop, sop)) {
        vkCmdSetStencilOp(g_cb, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)sop[0][0], (VkStencilOp)sop[0][1],
                          (VkStencilOp)sop[0][2], (VkCompareOp)sop[0][3]);
        vkCmdSetStencilOp(g_cb, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)sop[1][0], (VkStencilOp)sop[1][1],
                          (VkStencilOp)sop[1][2], (VkCompareOp)sop[1][3]);
    }
    if (DYN_NEW(keep, cmask, S.st_vmask)) {
        vkCmdSetStencilCompareMask(g_cb, VK_STENCIL_FACE_FRONT_BIT, S.st_vmask[0]);
        vkCmdSetStencilCompareMask(g_cb, VK_STENCIL_FACE_BACK_BIT, S.st_vmask[1]);
    }
    if (DYN_NEW(keep, wmask, S.st_wmask)) {
        vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_FRONT_BIT, S.st_wmask[0]);
        vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_BACK_BIT, S.st_wmask[1]);
    }
    if (DYN_NEW(keep, ref, S.st_ref)) {
        vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_FRONT_BIT, S.st_ref[0]);
        vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_BACK_BIT, S.st_ref[1]);
    }
    int i_dbe = S.poly.offset_en != 0;
    float bias[3] = {S.poff.units, g.feat.depthBiasClamp ? S.poff.clamp : 0.0f, S.poff.factor};
    if (DYN_NEW(keep, dbe, i_dbe)) vkCmdSetDepthBiasEnable(g_cb, i_dbe);
    if (DYN_NEW(keep, bias, bias)) vkCmdSetDepthBias(g_cb, bias[0], bias[1], bias[2]);
    if (DYN_NEW(keep, bc, S.blend_color)) vkCmdSetBlendConstants(g_cb, S.blend_color);
    int i_rd = S.raster_discard != 0;
    if (DYN_NEW(keep, rd, i_rd)) vkCmdSetRasterizerDiscardEnable(g_cb, S.raster_discard);
    if (!keep) D.vb_valid = 0;
    for (uint32_t i = 0; i < k.nbind; i++) {
        uint32_t b = k.bind[i].binding;
        if ((D.vb_valid >> b & 1) && D.vb[b] == vbufs[b] && D.voff[b] == voffs[b] && D.vstr[b] == vstrides[b]) continue;
        vkCmdBindVertexBuffers2(g_cb, b, 1, &vbufs[b], &voffs[b], NULL, &vstrides[b]);
        D.vb[b] = vbufs[b], D.voff[b] = voffs[b], D.vstr[b] = vstrides[b];
        D.vb_valid |= 1u << b;
    }
    if (!keep) D.ib = VK_NULL_HANDLE;
    D.valid = 1;
    occ_open();
    if (indexed && D.ib == ib && D.ioff == ioff && D.itype == (int)ivk) {
        vkCmdDrawIndexed(g_cb, (uint32_t)count, (uint32_t)instances, 0, base_vertex, (uint32_t)base_instance);
    } else if (indexed) {
        vkCmdBindIndexBuffer(g_cb, ib, ioff, ivk);
        D.ib = ib, D.ioff = ioff, D.itype = (int)ivk;
        vkCmdDrawIndexed(g_cb, (uint32_t)count, (uint32_t)instances, 0, base_vertex, (uint32_t)base_instance);
    } else {
        vkCmdDraw(g_cb, (uint32_t)count, (uint32_t)instances, (uint32_t)first, (uint32_t)base_instance);
    }
    g_real_draws++;
    g_pass_draws++;
    ff_perf.draws++;
    if (ranges) {
        depth_batch.range_last = range_end;
        ff_perf.batched += ranges;
        LOG_ONCE("vk: contiguous depth sections active, first group %d draws", ranges + 1);
#ifndef FF_PS4
        if (!g_diag_loop && plat_getenv("FF_DIAG_REPLAY_OUT")) rt_log("diag: merged %d extra depth sections", ranges);
#endif
    }
    if (batch) {
        depth_batch.committed = 1;
        ff_perf.batched += batch - 1;
        LOG_ONCE("vk: instanced depth meshes active, first group %d draws", batch);
    }
    if (flush && write_flush_eager()) {   // storage the shaders wrote goes back to guest memory before later work reads it
        g_flush_writes++;
        ff_perf.write_flushes++;
        g_rb_mark = g_nrb;   // (the draw / dispatch is recorded: its readbacks run now)
        cb_flush();
        cb_begin();
    } else if (direct_write) {   // placed storage written in place: later draws of the pass read it after a barrier
        end_rendering();
        g_direct_barriers++;
    }
    return 1;
}

#undef k

// For the stats thread's "pipes:" line (perf_stats.c), totals of the session
void vk_pipe_text(char *buf, size_t n) {
    uint32_t a[6] = {0};
    if (pb.ahead) ahead_stats(a);
    uint64_t found = pb.scan_found, made = pb.built_ahead;
    snprintf(buf, n, "new pipelines at their first use: %llu ready, %llu begun, %llu not begun; the replay thread stood still for %llu, "
             "%.0f ms, at most %.0f; %llu submissions read ahead in %.1f ms, %llu pipelines missing in them; by the shaders "
             "the game loads: %u of %u known pipelines, %llu made in %.0f ms (%llu of them used), %u waiting%s",
             (unsigned long long)pb.first[PB_READY], (unsigned long long)(pb.first[PB_BUILDING] + pb.first[PB_QUEUED]),
             (unsigned long long)pb.first[PB_PREPARING], (unsigned long long)pb.waits, pb.wait_ns / 1e6, pb.wait_max / 1e6,
             (unsigned long long)pb.scanned, pb.scan_ns / 1e6, (unsigned long long)found, a[3], a[2], (unsigned long long)made,
             pb.ahead_ns / 1e6, (unsigned long long)pb.used_ahead, a[5], pb.paused ? " for memory" : "");
}

// ---- compute
static CPipe *g_cpipes;

static CPipe *cpipe_find(const GfxShader *cs) {
    for (CPipe *c = __atomic_load_n(&g_cpipes, __ATOMIC_ACQUIRE); c; c = c->next)
        if (c->cs == cs) return c;
    return NULL;
}
static CPipe *cpipe_entry(const GfxShader *cs, int quiet, int known) {   // (as gpipe_entry)
    CPipe *c = cpipe_find(cs);
    if (c || !(c = calloc(1, sizeof *c))) return c;
    c->b.compute = 1, c->b.quiet = (uint8_t)quiet, c->b.known = (uint8_t)known, c->b.by = -1;
    c->cs = cs;
    VkDescriptorSetLayoutBinding b[MAX_BINDINGS];
    uint32_t nb;
    int fits = bindings_of(cs, VK_SHADER_STAGE_COMPUTE_BIT, NULL, 0, b, &nb);
    plat_mutex_lock(&g_pipes_lock);
    CPipe *had = cpipe_find(cs);
    if (!had) {
        c->l = fits ? layout_get(b, nb) : NULL;
        c->b.state = c->l ? PB_PREPARING : PB_FAILED;
        c->next = g_cpipes;
        __atomic_store_n(&g_cpipes, c, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&g_pipes_lock);
    if (!had) return c;
    free(c);
    return had;
}
// (a dispatch never goes without its pipeline: what it writes is read by later passes and frames)
static CPipe *cpipe_get(const GfxShader *cs, int how) {
    static CPipe *memo[1024];   // (by shader: the list has 200 to 300; the replay thread's, under g_lock)
    CPipe **q = &memo[((uint64_t)(uintptr_t)cs >> 5) * 0x9E3779B97F4A7C15ull >> 54], *c = *q;
    if ((!c || c->cs != cs) && (c = cpipe_entry(cs, warming, 0))) *q = c;
    int r = c ? pipe_want(&c->b, how) : 0;
    return r > 0 || (r < 0 && how != PIPE_WAIT) ? c : NULL;
}

static VkResult cpipe_create(CPipe *c) {   // (as gpipe_create)
    VkShaderModule m = module_for(c->cs, 0, 0, NULL);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL},
                                      c->l->pl, VK_NULL_HANDLE, 0};
    VkResult r = vkCreateComputePipelines(g.dev, VK_NULL_HANDLE, 1, &ci, NULL, &c->p);
    vkDestroyShaderModule(g.dev, m, NULL);
    if (r != VK_SUCCESS) {
        c->p = VK_NULL_HANDLE;
        rt_log("vk: vkCreateComputePipelines failed (%d)", (int)r);
    }
    return r;
}

// Run under the replay lock once at device initialization, before game frames.
// Pack entries missing on this host stay lazy. No captured pointers are loaded.
extern void disk_cache_ps4_stats(uint32_t *packaged, uint32_t *found, uint32_t *missed) __attribute__((weak));   // (FFRL's driver)
static void warm_recipes(const PipelineRecipe *recipes, size_t count, const char *source);
static void prewarm_read(void);
static int g_warm;   // the recipes are made
static const char *cache_identity(void);
static void prewarm_pipelines(void) {
    pb_start();
    prewarm_read();
    gfx_shader_booted();
    __atomic_store_n(&g_warm, 1, __ATOMIC_RELEASE);
    uint64_t left = plat_heap_free();
    int more = pb_auto && pb.threads == 1 && left >= BUILDER_HEAP;
    if (more) pb_more(1);
    if (pb_auto) rt_log("vk: %d pipeline builder threads from now on (%lld MiB of the heap free)", pb.threads,
                        left == ~0ull ? -1ll : (long long)(left >> 20));
}
static void prewarm_read(void) {
    const char *missed = plat_getenv("FF_PIPELINE_MISSED");
#ifdef FF_PS4
    char missed_path[512];
    snprintf(missed_path, sizeof missed_path, "%s/pipeline-missed-v1.history", diag_data_dir());
    if (!missed) missed = missed_path;
#endif
    if (missed && *missed && strcmp(missed, "0") && (missed_file = plat_open(missed, 1))) {
        int64_t have = plat_file_size(missed_file);   // appended to: the rows of every session until it is pulled
        missed_size = have > 0 ? (uint64_t)have / sizeof(HistoryRow) * sizeof(HistoryRow) : 0;
    }
    const char *path = plat_getenv("FF_PIPELINE_WARM");
#ifdef FF_PS4
    if (!path) path = "/app0/pipelines.nxj";
#endif
    if (path && !strcmp(path, "0")) return;
    PlatFile *file = path && *path ? plat_open(path, 0) : NULL;
    int64_t most = 2048;
#ifndef FF_PS4
    if (compile_only) most = 1 << 20;
#endif
    if (file) {
        int64_t bytes = plat_file_size(file);
        if (bytes > 0 && bytes % sizeof(PipelineRecipe) == 0 && bytes <= most * (int64_t)sizeof(PipelineRecipe)) {
            PipelineRecipe *r = malloc((size_t)bytes);
            if (r && plat_pread(file, r, bytes, 0) == bytes)
                warm_recipes(r, bytes / sizeof *r, "package");
            free(r);
        }
        plat_close(file);
    }
    const char *local = plat_getenv("FF_PIPELINE_HISTORY");
#ifdef FF_PS4
    char profile[512];
    snprintf(profile, sizeof profile, "%s/pipeline-v1.history", diag_data_dir());
    if (!local) local = profile;
#endif
    if (!local || !*local || !strcmp(local, "0")) return;
    history_file = plat_open(local, 1);
    if (!history_file) return;
    int64_t len = plat_file_size(history_file);
    if (len <= 0) return;
    size_t rows = len / sizeof(HistoryRow);
    if (rows > HISTORY_ROWS) rows = HISTORY_ROWS;
    PipelineRecipe *r = calloc(rows, sizeof *r);
    if (!r) return;
    for (size_t i = 0; i < rows; i++) {
        HistoryRow row;
        if (plat_pread(history_file, &row, sizeof row, history_size) != sizeof row ||
            row.checksum != hash64(&row.value, sizeof row.value)) break;
        r[i] = row.value;
        history_size += sizeof row;
    }
    if ((uint64_t)len != history_size) plat_truncate(history_file, history_size);
    warm_recipes(r, history_size / sizeof(HistoryRow), "history");
    free(r);
}

// The key of a recipe; 0: not one this build and device can use
static int recipe_key(GKey *k, const GfxShader *vs, const GfxShader *fs, int has_fs, const uint8_t *state) {
    memset(k, 0, sizeof *k);
    memcpy((uint8_t *)k + offsetof(GKey, cfmt), state, sizeof *k - offsetof(GKey, cfmt));
    k->vs = vs, k->fs = has_fs ? fs : NULL;
    if (!vs || gfx_shader_stage(vs) != GFX_STAGE_VS || (has_fs && (!fs || gfx_shader_stage(fs) != GFX_STAGE_FS)) ||
        k->nattr > 32 || k->nbind > 17 || k->ncolor > 8 || k->topo_class > 2 || k->layered > 1 || k->batched > 1 ||
        (k->depth_clamp && !g.feat.depthClamp)) return 0;
    if (!k->samples || k->samples & (k->samples - 1) || k->samples > 64 || k->poly_mode > 2 || k->depth_clamp > 1 || k->a2c > 1)
        return 0;
    for (uint32_t j = 0; j < k->nbind; j++)
        if (k->bind[j].binding > ZERO_BINDING || k->bind[j].inputRate > 1) return 0;
    for (uint32_t j = 0; j < k->nattr; j++)
        if (k->attr[j].binding > ZERO_BINDING || k->attr[j].location >= 32) return 0;
    return 1;
}

// One announced pipeline (pipe_ahead.c), prepared and made by builder thread `me`: 1, else 0. What it costs is memory:
// about 0.1 MiB of the heap and of the driver's memory each. It stops where the game or the driver may need that soon.
#define AHEAD_HEAP (40ull << 20)      // left free in the heap
#define AHEAD_DIRECT (96ull << 20)    // the largest free block of direct memory
static int g_low_seen;   // (tex_trim, below)
static int ahead_step(int me) {
    if (!__atomic_load_n(&g_warm, __ATOMIC_ACQUIRE)) return 0;   // (the boot's own come first)
    // Past the session's number only what the programs just made by the game need (file reads announce whole areas, and
    // would otherwise have used it up before the first fight)
    int over = __atomic_load_n(&pb.built_ahead, __ATOMIC_RELAXED) >= (uint64_t)pb.ahead;
    // (plat_direct_low counts for good: short is what the last trim has not seen yet. 12 MiB more to go on than to stop)
    int low = plat_direct_low() != __atomic_load_n(&g_low_seen, __ATOMIC_RELAXED) || plat_direct_free() < AHEAD_DIRECT ||
              plat_heap_free() < AHEAD_HEAP + (pb.paused ? 12ull << 20 : 0);
    if (low != pb.paused) {
        pb.paused = low;
        rt_log("vk: pipelines made ahead %s (heap %llu MiB free, largest free block %llu MiB, %llu made)", low ? "wait: memory is short" : "go on",
               (unsigned long long)(plat_heap_free() >> 20), (unsigned long long)(plat_direct_free() >> 20), (unsigned long long)pb.built_ahead);
    }
    AheadPipe a;
    // (the game's own reads come first: what file reads announced waits until it has read nothing for 0.1 s)
    if (low || !ahead_next(&a, over || (fs_romfs_idle && !fs_romfs_idle(100000000ull)))) return 0;
    const GfxShader *sh = gfx_shader_packed(a.vs), *fs = a.fs ? gfx_shader_packed(a.fs) : NULL;
    PipeBuild *b = NULL;
    if (!a.state) {
        CPipe *c = sh && gfx_shader_stage(sh) == GFX_STAGE_CS ? cpipe_entry(sh, 2, 0) : NULL;
        if (c) b = &c->b;
    } else {
        GKey k;
        GPipe *gp = recipe_key(&k, sh, fs, a.fs != NULL, a.state) ? gpipe_entry(&k, gkey_hash(&k), 2, 0) : NULL;
        if (gp) b = &gp->b;
    }
    if (!b) return 1;
    plat_mutex_lock(&pb.m);
    int mine = b->state == PB_PREPARING;
    if (mine) b->state = PB_BUILDING, b->by = (int8_t)me;
    plat_mutex_unlock(&pb.m);
    if (!mine) return 1;
    uint64_t start = plat_now_ns();
    pipe_build(b, 1);
    __atomic_fetch_add(&pb.ahead_ns, plat_now_ns() - start, __ATOMIC_RELAXED);
    __atomic_fetch_add(&pb.built_ahead, 1, __ATOMIC_RELAXED);
    return 1;
}

static void warm_recipes(const PipelineRecipe *recipes, size_t count, const char *source) {
    uint64_t start = plat_now_ns();
    int graphics = 0, compute = 0, later = 0;
    size_t n = 0;
    PipeBuild **all = calloc(count ? count : 1, sizeof *all);
    if (!all) return;
    warming = 1;
    for (size_t i = 0; i < count; i++) {
        const PipelineRecipe *r = recipes + i;
        if (r->magic != PIPE_MAGIC || r->size != sizeof *r || r->compute > 1 || r->has_fs > 1) continue;
        const GfxShader *sh = gfx_shader_packed(r->first);
        if (!sh) continue;
        if (r->compute) {
            // second[0]: a compute shader no session has used yet (tools/nx2jaguar_pipelines.py --pack). Boot does not wait
            // for those: the builder threads make them while the game starts, a dispatch that comes first takes its own.
            int guess = r->second[0] != 0;
            if (guess && !pb.threads) continue;
            CPipe *c = gfx_shader_stage(sh) == GFX_STAGE_CS ? cpipe_get(sh, guess ? PIPE_BACK : PIPE_QUEUE) : NULL;
            if (c && guess) later++;
            else if (c) c->b.known = 1, all[n++] = &c->b;
            continue;
        }
        GKey k;
        GPipe *gp = recipe_key(&k, sh, r->has_fs ? gfx_shader_packed(r->second) : NULL, r->has_fs, r->state)
                        ? gpipe_get(&k, PIPE_QUEUE, NULL, NULL) : NULL;
        if (gp) all[n++] = &gp->b;
    }
    uint64_t queued = plat_now_ns();
    // Last to first: this thread takes from the end of the queue, the builder threads from its start
    for (size_t i = n; i--;)
        if (pipe_want(all[i], PIPE_WAIT) > 0) all[i]->compute ? compute++ : graphics++;
    warming = 0;
    free(all);
    rt_log("vk: prewarmed %d graphics and %d compute pipelines from %s in %.1f ms (%.1f ms to read and prepare them, "
           "%d builder threads); %d more compute pipelines follow in the background", graphics, compute, source,
           (plat_now_ns() - start) / 1e6, (queued - start) / 1e6, pb.threads, later);
    if (disk_cache_ps4_stats) {
        uint32_t packaged, found, missed;
        disk_cache_ps4_stats(&packaged, &found, &missed);
        rt_log("vk: the driver's shader cache (identity %s) so far: %u found in the package, %u on the disk, %u not found "
               "(compiled)", cache_identity(), packaged, found - packaged, missed);
        // Pipelines are made ahead only from the package's cache (a few ms each): compiled, 150 to 250 ms each, they would
        // keep a core busy for minutes of play. (Judged by the package's own recipes, all of which are in it.)
        if (pb.ahead && !strcmp(source, "package") && packaged < (found - packaged + missed)) {
            pb.ahead = 0;
            rt_log("vk: no pipelines are made ahead: the package's compiled ones do not fit this console");
        }
    }
}

// The identity in every entry of the driver's shader cache (tools/driver_pc/driver_cache.py list shows a file's)
static const char *cache_identity(void) {
    static char hex[2 * VK_UUID_SIZE + 1];
    for (int i = 0; i < VK_UUID_SIZE; i++) snprintf(hex + 2 * i, 3, "%02x", g.props.pipelineCacheUUID[i]);
    return hex;
}

#ifndef FF_PS4
// FF_PIPELINE_COMPILE=1 (main.c): the recipes' pipelines are made (FF_PIPELINE_WARM), then the driver is closed, which
// writes what its shader cache still holds. With the PC build of the PS4's driver this fills the cache the package ships
// (tools/make_driver_cache.sh). No game, no frames.
int vk_compile_main(void) {
    compile_only = 1;
    plat_mutex_lock(&g_lock);
    uint64_t start = plat_now_ns();
    device_up();
    for (CPipe *c = g_cpipes; c; c = c->next) pipe_want(&c->b, PIPE_WAIT);   // (those made after boot)
    plat_mutex_unlock(&g_lock);
    rt_log("compile: %llu graphics pipelines, %llu failed, %.1f s", (unsigned long long)g_npipes_real,
           (unsigned long long)g_pipe_fail, (plat_now_ns() - start) / 1e9);
    vkDeviceWaitIdle(g.dev);
    // (the PS4's driver on the PC, tools/driver_pc/shim.c: its shader cache's lookups, its part of the heap)
    void *lib = plat_getenv("FF_VK_LIB") ? dlopen(plat_getenv("FF_VK_LIB"), RTLD_NOW | RTLD_NOLOAD) : NULL;
    void (*cache)(uint32_t *, uint32_t *, uint32_t *) = lib ? (void (*)(uint32_t *, uint32_t *, uint32_t *))dlsym(lib, "ps4drv_shader_cache") : NULL;
    void (*heap)(size_t *, size_t *, size_t *) = lib ? (void (*)(size_t *, size_t *, size_t *))dlsym(lib, "ps4drv_heap") : NULL;
    void (*report)(void) = lib ? (void (*)(void))dlsym(lib, "ps4drv_heap_report") : NULL;
    uint32_t packaged = 0, found = 0, missed = 0;
    size_t live = 0, peak = 0, calls = 0;
    if (cache) cache(&packaged, &found, &missed);
    if (heap) heap(&live, &peak, &calls);
    if (report) report();
    struct mallinfo2 all = mallinfo2();
    rt_log("compile: shader cache %s: %u found (%u in the package's), %u not; heap %.1f MiB in use (the driver %.1f, at most "
           "%.1f, %zu calls)", cache_identity(), found, packaged, missed, (all.uordblks + all.hblkhd) / 1048576.0, live / 1048576.0, peak / 1048576.0, calls);
    PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(g.dev, "vkDestroyDevice");
    if (destroy) destroy(g.dev, NULL);
    vkDestroyInstance(g.inst, NULL);
    rt_log("compile: done");
    return g_pipe_fail ? 1 : 0;
}
#endif

// A dispatch that does not run: the storage bound for it since the dispatch before is recorded (skip_add above).
static void skip_dispatch(uint16_t fresh) {
    for (int i = 0; i < 16; i++)
        if (fresh >> i & 1) skip_add(S.ssbo[NVN_SHADER_STAGE_COMPUTE][i].addr, S.ssbo[NVN_SHADER_STAGE_COMPUTE][i].size);
}

// x, y, z: the group counts; or ind_buf/ind_off: placed memory holding them (an indirect dispatch the GPU reads)
static void op_dispatch(uint32_t x, uint32_t y, uint32_t z, VkBuffer ind_buf, uint64_t ind_off) {
    static uint64_t n;
    n++;
    int unbound;
    uint16_t fresh = g_cs_fresh;
    g_cs_fresh = 0;
    if (S.render_off) { g_dispatch_skips++; return; }   // (rendering disabled: the GPU skips it too)
    if (!shaders_on()) {
        g_dispatch_skips++;
        skip_dispatch(fresh);
        return;
    }
    const GfxShader *cs = stage_shader(2, &unbound);
    uint8_t lost[32];
    if (!cs) gfx_shader_missed(lost);   // (not a fragment shader's: draw_real)
    CPipe *c = cs ? cpipe_get(cs, PIPE_WAIT) : NULL;
    if (!c) {
        skip_dispatch(fresh);
        if (!g_dispatch_skips++) rt_log("vk: first dispatch skipped (%s)", unbound ? "no compute program" : cs ? "pipeline" : "translation failed");
        return;
    }
    if (!x || !y || !z) return;
    end_rendering();
    Binds *B = binds_begin();
    B->dispatch[0] = x, B->dispatch[1] = y, B->dispatch[2] = z;
    B->ind_buf = ind_buf, B->ind_off = ind_off;
    binds_buffer(B, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, support_bank((float)S.pass_w, (float)S.pass_h, 1.0f));
    stage_binds(cs, NVN_SHADER_STAGE_COMPUTE, 2, 0, B);
    if (B->bad) {
        skip_dispatch(fresh);
        if (!g_dispatch_skips++) rt_log("vk: first dispatch skipped (a resource it reads is missing)");
        return;
    }
    int flush = B->flush;
    barrier();   // (also orders storage written in place before later work)
    vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->p);
    ff_perf.pipe_binds++;
    dset_bind(c->l, B, VK_PIPELINE_BIND_POINT_COMPUTE, 1);
    if (ind_buf) vkCmdDispatchIndirect(g_cb, ind_buf, ind_off);
    else vkCmdDispatch(g_cb, x, y, z);
    barrier();
    g_kick_ok = 1;
    g_real_dispatches++;
    ff_perf.dispatches++;
    if (flush && write_flush_eager()) {
        g_flush_writes++;
        ff_perf.write_flushes++;
        g_rb_mark = g_nrb;   // (the draw / dispatch is recorded: its readbacks run now)
        cb_flush();
        cb_begin();
    }
}

static void gs_stats_log(void) {
    {
        char b[256];
        int n = 0;
        for (int i = 0; i < 16 && g_hz_at[i].line; i++)
            n += snprintf(b + n, sizeof b - (size_t)n, " line %d: %llu", g_hz_at[i].line, (unsigned long long)g_hz_at[i].n);
        if (n) rt_log("vk: read-after-GPU-write waits by reader (vk_backend.c):%s", b);
    }
    uint64_t ok = 0, bad = 0, disk = 0, xl = 0;
    gfx_shader_stats(&ok, &bad, &disk, &xl);
    rt_log("vk: game shaders: %llu draws and %llu dispatches with them (%llu dispatches skipped, %llu flushes for storage "
           "writes); shaders %llu ok / %llu failed (%llu from the disk cache, %llu translated); %llu pipelines (%llu "
           "failed), %llu modules (%llu failed, %llu layered vertex stages); %llu textures bound, %llu dummies; memo hits %llu; %llu indirect draws "
           "(%llu empty)",
           (unsigned long long)g_real_draws, (unsigned long long)g_real_dispatches, (unsigned long long)g_dispatch_skips,
           (unsigned long long)g_flush_writes, (unsigned long long)ok, (unsigned long long)bad, (unsigned long long)disk,
           (unsigned long long)xl, (unsigned long long)g_npipes_real, (unsigned long long)g_pipe_fail,
           (unsigned long long)g_modules, (unsigned long long)g_module_fail, (unsigned long long)g_layer_vs,
           (unsigned long long)g_tex_bound,
           (unsigned long long)g_tex_dummy, (unsigned long long)g_memo_hits, (unsigned long long)st.draws_ind,
           (unsigned long long)st.draws_ind_empty);
    uint64_t from_pack = 0, misses = 0;
    gfx_shader_pack_stats(&from_pack, &misses);
    rt_log("vk: %llu GPU waits, %.2f s waiting; %llu early submissions, %llu clears of shader-written storage on the GPU; "
           "%.1f MiB of buffers staged for the game's shaders; shaders from the pack %llu, missing from pack and cache %llu",
           (unsigned long long)g_waits, g_wait_ns / 1e9, (unsigned long long)g_kicks, (unsigned long long)g_fwd_fills,
           g_staged_bytes / 1048576.0, (unsigned long long)from_pack, (unsigned long long)misses);
    rt_log("vk: placed pools: %d now (%.1f MiB, peak %.1f MiB), %llu placed, %llu kept the copying path; %llu bindings "
           "in place, %llu staged from placed memory; hazard waits %llu (read after GPU write %llu, write after GPU read "
           "%llu, write after GPU write %llu, %.2f s); %llu copies/fills on the GPU, %llu barriers for in-place writes",
           g_npl, g_pl_bytes / 1048576.0, g_pl_peak / 1048576.0, (unsigned long long)g_pl_made,
           (unsigned long long)g_pl_refused, (unsigned long long)g_pl_direct, (unsigned long long)g_pl_staged,
           (unsigned long long)(g_syncs[HZ_RAW] + g_syncs[HZ_WAR] + g_syncs[HZ_WAW]), (unsigned long long)g_syncs[HZ_RAW],
           (unsigned long long)g_syncs[HZ_WAR], (unsigned long long)g_syncs[HZ_WAW], g_sync_ns / 1e9,
           (unsigned long long)g_gpu_ops, (unsigned long long)g_direct_barriers);
    for (int i = 0; i < FB_N; i++)
        if (fb_count[i]) rt_log("vk: draws %s because of %s: %llu", fallback_debug() ? "on the debug shaders" : "skipped",
                                fb_names[i], (unsigned long long)fb_count[i]);
    if (g_skip_copies)
        rt_log("vk: %llu buffer copies read storage of skipped compute dispatches (%.1f KiB of it copied as zeros)",
               (unsigned long long)g_skip_copies, g_skip_bytes / 1024.0);
    if (g_occ_reports)
        rt_log("vk: SAMPLES_PASSED reports: %llu, %llu of them with samples", (unsigned long long)g_occ_reports,
               (unsigned long long)g_occ_visible);
    rt_log("vk: replay memos: driver banks reused %llu / staged %llu (gfx_bank_reuse %d), descriptor sets reused %llu / "
           "written %llu (gfx_dset_reuse %d), buffer textures reused %llu and texel views %llu, made %llu (gfx_texel_reuse %d), "
           "redundant state skipped (gfx_cmd_state %d)",
           (unsigned long long)g_bank_hits, (unsigned long long)g_bank_misses, bank_reuse_on(),
           (unsigned long long)RC.set_hits, (unsigned long long)RC.set_misses, dset_reuse_on(),
           (unsigned long long)g_texel_reused, (unsigned long long)g_bvm_hits, (unsigned long long)g_bv_made, texel_reuse_on(), cmd_state_on());
}

// ---------------------------------------------------------------- the replay
static void cpu_report(uint64_t addr) {
    if (!guest_src(addr, 16)) return;
    uint64_t rec[2] = {0, (uint64_t)((unsigned __int128)kern_now_ns() * 12 / 625)};
    memcpy((void *)(uintptr_t)addr, rec, sizeof rec);
}

static void cpu_effect(uint32_t op, const void *a) {
    if (op == OP_SIGNAL_EVENT) {
        const p_signal_event *e = a;
        if (e->mode == NVN_EVENT_SIGNAL_MODE_ADD) __atomic_fetch_add(e->val, e->value, __ATOMIC_RELEASE);
        else __atomic_store_n(e->val, e->value, __ATOMIC_RELEASE);
    } else if (op == OP_REPORT_COUNTER) {
        cpu_report(((const p_report_counter *)a)->addr);
    }
}

// The game's Maxwell shaders as bound: each distinct stage bound is counted, and with
// FF_GFX_SHADER_DUMP=<dir> written once as <dir>/<stage>_<hash>.bin: the 0x880-byte control section, then the code
// (control +0x704 bytes) and the c1 constants after it, the inputs TotK's gfx_shader.c hands totk_xlate.
static uint64_t g_shaders;
static void shader_note(const p_bind_program *b) {
    static uint64_t *seen;
    static uint32_t cap, n;
    static const char *dir;
    static int init;
    // Once per program (its serial is new whenever its shaders are set): the hash below reads all of the code, which at
    // every bind of a frame was 16% of the replay thread's time.
    static uint64_t noted[4096];
    uint64_t *seat = &noted[b->serial & 4095];
    if (b->serial && *seat == b->serial) return;
    *seat = b->serial;
    if (!init) {
        init = 1;
        dir = plat_getenv("FF_GFX_SHADER_DUMP");
        if (dir) plat_mkdir_p(dir);
    }
    for (int i = 0; i < 3; i++) {
        const p_prog_stage *s = &b->st[i];
        if (!s->ctl || !s->code || !s->len || !guest_src((uintptr_t)s->code, s->len)) continue;
        uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)i;
        for (uint32_t k = 0; k < s->len; k++) h = (h ^ s->code[k]) * 0x100000001b3ull;
        if (n * 2 >= cap) {
            uint32_t oc = cap;
            uint64_t *old = seen;
            cap = cap ? cap * 2 : 4096;
            seen = calloc(cap, 8);
            for (uint32_t k = 0; k < oc; k++)
                if (old[k]) {
                    uint32_t j = (uint32_t)(old[k] * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
                    while (seen[j]) j = (j + 1) & (cap - 1);
                    seen[j] = old[k];
                }
            free(old);
        }
        uint32_t j = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
        while (seen[j] && seen[j] != h) j = (j + 1) & (cap - 1);
        if (seen[j]) continue;
        seen[j] = h;
        n++;
        g_shaders++;
        if (dir) {
            char path[512];
            static const char *names[3] = {"vs", "fs", "cs"};
            snprintf(path, sizeof path, "%s/%s_%016llx.bin", dir, names[i], (unsigned long long)h);
            PlatFile *f = plat_open(path, 1);
            if (f) {
                uint64_t total = s->len;   // the code, and 256 bytes of c1 at its offset (control +0x700)
                if (s->c1 && (uint64_t)s->c1 + 0x100 > total && guest_src((uintptr_t)s->code, (uint64_t)s->c1 + 0x100))
                    total = (uint64_t)s->c1 + 0x100;
                plat_pwrite(f, s->ctl, 0x880, 0);
                plat_pwrite(f, s->code, total, 0x880);
                plat_close(f);
            }
        }
    }
}

static void defer_effect(uint32_t op, const void *a) {
    if (g_ndef == g_capdef) g_def = realloc(g_def, sizeof *g_def * (size_t)(g_capdef = g_capdef ? g_capdef * 2 : 256));
    g_def[g_ndef++] = (Deferred){op, a};
}

// The GPU forms of the replay's buffer copies and fills: only for placed memory that recorded GPU work reads or
// writes (the CPU form would wait for it). 1 when recorded.
static int gpu_wanted(uint64_t a, uint64_t n) { return rs_hit(&g_hw, a, n) || rs_hit(&g_hr, a, n); }

static int gpu_copy(uint64_t src, uint64_t dst, uint64_t n) {
    VkBuffer sb, db;
    uint64_t so, dof;
    if (!n || !g_direct || (src < dst + n && dst < src + n) || !(gpu_wanted(src, n) || gpu_wanted(dst, n)) ||
        !placed_buf(src, n, &sb, &so) || !placed_buf(dst, n, &db, &dof))
        return 0;
    end_rendering();
    barrier();
    VkBufferCopy c = {so, dof, n};
    vkCmdCopyBuffer(g_cb, sb, db, 1, &c);
    barrier();
    rs_add(&g_hr, src, n);
    rs_add(&g_hw, dst, n);
    g_gpu_ops++;
    return 1;
}

static int gpu_fill(uint64_t dst, uint64_t n, uint32_t value) {
    VkBuffer db;
    uint64_t dof;
    if (!n || !g_direct || dst % 4 || !gpu_wanted(dst, n) || !placed_buf(dst, n, &db, &dof)) return 0;
    end_rendering();
    barrier();
    vkCmdFillBuffer(g_cb, db, dof, n, value);
    barrier();
    rs_add(&g_hw, dst, n);
    g_gpu_ops++;
    return 1;
}

// FF_GFX_TRACE=<seconds>: from that time on, every replayed op is logged and the GPU work of the op before it runs
// (and is waited for) first, so a driver crash follows the log line of the op that recorded it.
static int g_trace_noflush;   // FF_GFX_TRACE=<seconds>n: logged, not run op by op
static int trace_on(void) {
    static int64_t at = -2;
    static uint64_t t0;
    if (at == -2) {
        const char *e = plat_getenv("FF_GFX_TRACE");
        at = e ? atoi(e) : -1;
        g_trace_noflush = e && strchr(e, 'n');
        t0 = plat_now_ns();
    }
    return at >= 0 && plat_now_ns() - t0 >= (uint64_t)at * 1000000000ull;
}

// Only an isolated, single, depth-test-only bounding box immediately followed by
// its sample report qualifies. Keep multi-box draws and all rendering passes intact.
static int predict_box(const op_hdr *h, const p_draw_idx *d) {
    if (!occ_fresh || !g_occ_pool || occ_ordinal >= OCC_HISTORY || g_occ_open ||
        d->count != 36 || d->instances != 1 || d->prim != NVN_DRAW_PRIMITIVE_TRIANGLES ||
        !S.ds.dt || S.ds.dw || S.ds.st || S.gs || S.render_off || dg_rec || pd_frame_on()) return 0;
    const op_hdr *next = nvn_op_next(h);
    if (next->op != OP_REPORT_COUNTER ||
        ((const p_report_counter *)nvn_op_payload(next))->type != NVN_COUNTER_TYPE_SAMPLES_PASSED) return 0;
    static int enabled = -1;
    if (enabled < 0) enabled = ff_cfg_on("gfx_predict_boxes", 0);
    if (!enabled || !begin_rendering() || !S.dt || !S.dt->tf.depth) return 0;
    for (int i = 0; i < S.ncolor; i++)
        if (S.ct[i] && ((S.chmask.mask >> (4*i)) & 15)) return 0;
    ff_perf.box_tests++;
    occ_box = 1;
    // Stagger real tests over five frames. A zero result is always retested next frame.
    uint64_t age = st.presents - occ_history[occ_ordinal].frame;
    if (!occ_history[occ_ordinal].visible || !age || age > 4 ||
        (st.presents + occ_ordinal) % 5 == 0) return 0;
    // Don't skip a shader that could modify storage.
    for (int k = 0; k < 2; k++) {
        if (k && !S.sh[k].ctl) continue;
        int unbound;
        const GfxShader *sh = stage_shader(k, &unbound);
        const GfxShaderRes *r;
        if (!sh || gfx_shader_resources(sh, GFX_RES_IMG, &r)) return 0;
        int n = gfx_shader_resources(sh, GFX_RES_SSBO, &r);
        for (int i = 0; i < n; i++) if (r[i].flags & 1) return 0;
    }
    occ_predicted = 1;
    g_occ_carry = 1;
    ff_perf.box_saved++;
    return 1;
}

static inline void key_set(void *state, const void *v, size_t n) {   // state a pipeline key is made of
    if (memcmp(state, v, n)) memcpy(state, v, n), g_key_rev++;
}

// The commands that only set state a pipeline is chosen by: the replay's, and scan_walk's for submissions still to come
static const int prog_bits[3] = {NVN_SHADER_STAGE_VERTEX_BIT, NVN_SHADER_STAGE_FRAGMENT_BIT, NVN_SHADER_STAGE_COMPUTE_BIT};
static void state_op(uint32_t op, const void *a) {
    switch (op) {
    case OP_SET_RT:
        memcpy(&S.rt, a, sizeof S.rt);
        S.has_rt = 1;
        break;
    case OP_BIND_PROGRAM: {
        const p_bind_program *b = a;
        S.prog = b->serial;
        for (int k = 0; k < 3; k++)
            if (b->stages & prog_bits[k]) S.sh[k] = b->st[k];
        if (b->stages & NVN_SHADER_STAGE_GEOMETRY_BIT) S.gs = b->prog && (b->present & 1u << 2);
        if (b->stages & (NVN_SHADER_STAGE_GEOMETRY_BIT | NVN_SHADER_STAGE_TESS_CONTROL_BIT | NVN_SHADER_STAGE_TESS_EVALUATION_BIT))
            LOG_ONCE("vk: a program bind's stage mask includes geometry / tessellation bits (first %#x): only vertex, "
                     "fragment and compute stages are taken", b->stages);
        break;
    }
    case OP_BIND_STATE: {
        const p_bind_state *b = a;
        switch (b->kind) {
        case 0: { blend_st x; memcpy(&x, b->bytes, sizeof x); if (x.target < 8) key_set(&S.blend[x.target], &x, sizeof x); break; }
        case 1: key_set(&S.color, b->bytes, sizeof S.color); break;
        case 2: key_set(&S.chmask, b->bytes, sizeof S.chmask); break;
        case 3: key_set(&S.ms, b->bytes, sizeof S.ms); break;
        case 4: key_set(&S.poly, b->bytes, sizeof S.poly); break;
        case 5: memcpy(&S.ds, b->bytes, sizeof S.ds); break;
        case 6: memcpy(&S.point_size, b->bytes, 4); break;
        case 7: {   // depth bounds: u32 enable, float min, float max
            uint32_t en;
            memcpy(&en, b->bytes, 4), memcpy(S.dbounds, b->bytes + 4, 8);
            S.dbounds_en = en != 0;
            if (S.dbounds_en && !g.feat.depthBounds) LOG_ONCE("vk: the depth-bounds test is not supported here: not applied");
            break;
        }
        default: break;
        }
        break;
    }
    case OP_BIND_VATTR: {
        const p_bind_vattr *v = a;
        for (int i = 0; i < v->n && v->first + i < 16; i++) key_set(&S.va[v->first + i], &v->st[i], sizeof S.va[0]);
        break;
    }
    case OP_BIND_VSTREAM: {
        const p_bind_vstream *v = a;
        for (int i = 0; i < v->n && v->first + i < 16; i++) {
            vs_st *to = &S.vs[v->first + i];
            key_set(&to->divisor, &v->st[i].divisor, sizeof to->divisor);
            to->stride = v->st[i].stride;   // (dynamic)
        }
        break;
    }
    case OP_BIND_TEX: case OP_BIND_IMG: {
        const p_bind_handles *b = a;
        if (b->stage < 0 || b->stage >= 6) break;
        uint64_t *dst = op == OP_BIND_TEX ? S.tex[b->stage] : S.img[b->stage];
        for (int i = 0, n = op == OP_BIND_TEX ? 128 : 16; i < b->n; i++)
            if (b->first + i >= 0 && b->first + i < n && dst[b->first + i] != b->h[i])
                dst[b->first + i] = b->h[i], c2_revision[b->stage]++;
        break;
    }
    case OP_DEPTH_CLAMP: key_set(&S.depth_clamp, &((const p_flag *)a)->value, sizeof S.depth_clamp); break;
    case OP_RENDER_ENABLE: S.render_off = !((const p_flag *)a)->value; break;
    default: break;
    }
}

static void replay(uint64_t handle, int depth) {
    if (depth > 8) rt_fatal("vk: command calls nested deeper than 8");
    for (const op_hdr *h = nvn_op_first(handle);; h = nvn_op_next(h)) {
        const void *a = nvn_op_payload(h);
        st.ops++;
        g_op_no++;
        if (g_stage_short && g_recording && !g_in_op) {   // (stage_slow: the blocks are full; cb_run closes an open query)
            cb_flush();
            cb_begin();
        }
        if (g_kick_ok && !S.rendering && h->op != OP_END) kick_poll();
        if (trace_on()) {
            if (g_recording && !g_trace_noflush) {
                cb_flush();
                cb_begin();
            }
            rt_log("vk trace: op %s", h->op < OP_COUNT_ ? nvn_op_name(h->op) : "?");
        }
        switch (h->op) {
        case OP_END: return;
        case OP_BEGIN: case OP_FENCE_SYNC: break;
        case OP_CALL: replay(((const p_jump *)a)->target, depth + 1); break;
        case OP_REPORT_COUNTER:
            if (((const p_report_counter *)a)->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) {
                occ_report(((const p_report_counter *)a)->addr);
                break;
            }
            defer_effect(h->op, a);
            break;
        case OP_SIGNAL_EVENT: defer_effect(h->op, a); break;
        case OP_RESET_COUNTER:
            if (((const p_reset_counter *)a)->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) occ_reset();
            break;
        // Buffer copies, fills and uniform updates: on the CPU in replay order (later copies and draws read the
        // result), after the recorded GPU work that uses the bytes (hazards). Copies and fills of placed memory that
        // recorded work uses go on the GPU instead, so that work need not be waited for; uniform updates stay on the
        // CPU (the uniform snapshots of later draws read them there).
        case OP_COPY_B2B: {
            const p_copy_b2b *b = a;
            if (!guest_src(b->src, b->size) || !guest_src(b->dst, b->size)) { st.skip_mem++; break; }
            if (g_nskip && skip_hit(b->src, b->size)) {   // out of a skipped dispatch's storage: on the CPU, as zeros
                const uint8_t *s = cpu_src(b->src, b->size);
                uint8_t *d = cpu_dst(b->dst, b->size);
                memmove(d, s, b->size);
                skip_zero_copy(b->src, d, b->size);
                skip_clear(b->dst, b->size);
                break;
            }
            skip_clear(b->dst, b->size);
            if (gpu_copy(b->src, b->dst, b->size)) break;
            {   // the source is storage a shader wrote in this run (forwarding): copied on the GPU into new staging
                // for the destination, which is read back at the end like the shader's own write
                VkBuffer fsb, fdb;
                uint64_t fso, fdo;
                uint8_t *fsp;
                if (!(b->src < b->dst + b->size && b->dst < b->src + b->size) &&
                    fwd_find(b->src, b->size, 1, &fsb, &fso, &fsp)) {
                    uint64_t gen = g_arena_gen;
                    uint8_t *fdp = stage_try(b->size, 16, &fdb, &fdo);
                    if (fdp && gen == g_arena_gen) {   // (else the run went to the GPU for room: the source is in guest memory)
                        end_rendering();
                        barrier();
                        VkBufferCopy fc = {fso, fdo, b->size};
                        vkCmdCopyBuffer(g_cb, fsb, fdb, 1, &fc);
                        barrier();
                        readback_guest((Readback){(uint8_t *)(uintptr_t)b->dst, fdp, 1, b->size, b->size, b->size, 0});
                        break;
                    }
                }
            }
            const uint8_t *s = cpu_src(b->src, b->size);
            memmove(cpu_dst(b->dst, b->size), s, b->size);
            break;
        }
        case OP_CLEAR_BUF: {
            const p_clear_buf *f = a;
            if (!guest_src(f->addr, f->size)) break;
            skip_clear(f->addr, f->size);
            if (gpu_fill(f->addr, f->size & ~3ull, f->value) || fwd_fill(f->addr, f->size & ~3ull, f->value)) break;
            uint32_t *d = (uint32_t *)cpu_dst(f->addr, f->size);
            for (uint64_t i = 0; i < f->size / 4; i++) d[i] = f->value;
            break;
        }
        case OP_UPDATE_UB: {
            const p_update_ub *u = a;
            if (!guest_src(u->dst, u->size)) break;
            skip_clear(u->dst, u->size);
            memcpy(cpu_dst(u->dst, u->size), u->data, u->size);
            break;
        }
        case OP_SET_RT:
            end_rendering();
            state_op(h->op, a);
            break;
        case OP_CLEAR_COLOR: op_clear_color(a); break;
        case OP_CLEAR_DS: op_clear_ds(a); break;
        case OP_VIEWPORTS: {
            const p_viewports *v = a;
            if (v->first == 0 && v->n > 0) memcpy(S.vp, v->v[0], sizeof S.vp), S.has_vp = 1;
            break;
        }
        case OP_SCISSOR: S.sc = *(const p_scissor *)a; S.has_sc = 1; break;
        case OP_BIND_PROGRAM: shader_note(a); state_op(h->op, a); break;
        case OP_BIND_STATE: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_DEPTH_CLAMP: case OP_RENDER_ENABLE:
            state_op(h->op, a);
            break;
        case OP_BIND_UBO: case OP_BIND_SSBO: {
            const p_bind_buf *b = a;
            if (b->stage < 0 || b->stage >= 6 || b->index < 0) break;
            if (h->op == OP_BIND_SSBO || b->stage == NVN_SHADER_STAGE_COMPUTE) c0_revision[b->stage]++;
            if (h->op == OP_BIND_UBO && b->index < 18) {
                S.ubo[b->stage][b->index] = *b;
                _mm_prefetch((const char *)&g_srh[sr_slot(b->addr, b->size)], _MM_HINT_T0);   // (buf_copy: staged already?)
            }
            else if (h->op == OP_BIND_SSBO && b->index < 16) {
                S.ssbo[b->stage][b->index] = *b;
                if (b->stage == NVN_SHADER_STAGE_COMPUTE) g_cs_fresh |= (uint16_t)(1u << b->index);
            }
            break;
        }
        case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: {
            const p_bind_handles *b = a;

            int n = h->op == OP_BIND_TEX ? 128 : h->op == OP_BIND_SAMP ? 32 : 16;
            if (b->stage < 0 || b->stage >= 6) break;
            uint64_t *dst = h->op == OP_BIND_TEX ? S.tex[b->stage] :
                            h->op == OP_BIND_SAMP ? S.samp[b->stage] : S.img[b->stage];
            for (int i = 0; i < b->n; i++) {
                int j = b->first + i;
                if (j >= 0 && j < n && dst[j] != b->h[i]) {
                    dst[j] = b->h[i];
                    c2_revision[b->stage]++;
                    uint32_t id = (uint32_t)(b->h[i] & 0xfffff);
                    if (h->op == OP_BIND_TEX && id < g_ntreg)   // (its draw looks for the view in one of these)
                        _mm_prefetch((const char *)&g_rview[id], _MM_HINT_T0), _mm_prefetch((const char *)&g_tview[id], _MM_HINT_T0);
                }
            }
            break;
        }
        case OP_STENCIL: {
            const p_stencil *t = a;
            for (int f = 0; f < 2; f++) {
                if (!(t->face == NVN_FACE_FRONT_AND_BACK || (f == 0 && t->face == NVN_FACE_FRONT) || (f == 1 && t->face == NVN_FACE_BACK)))
                    continue;
                if (t->which == 0) S.st_vmask[f] = (uint32_t)t->value_mask;
                else if (t->which == 1) S.st_wmask[f] = (uint32_t)t->mask;
                else S.st_ref[f] = (uint32_t)t->ref;
            }
            break;
        }
        case OP_POLY_OFFSET: S.poff = *(const p_poly_offset *)a; break;
        case OP_BLEND_COLOR: memcpy(S.blend_color, ((const p_blend_color *)a)->rgba, 16); break;
        case OP_DEPTH_RANGE: {
            const p_depth_range *d = a;
            S.depth_range[0] = d->n, S.depth_range[1] = d->f;
            break;
        }
        case OP_RASTER_DISCARD: S.raster_discard = ((const p_flag *)a)->value; break;
        case OP_PRIM_RESTART: S.restart = *(const p_prim_restart *)a; break;
        case OP_DISPATCH: {
            const p_dispatch *d = a;
            g_in_op = 1, g_rb_mark = g_nrb;
            op_dispatch((uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z, VK_NULL_HANDLE, 0);
            g_in_op = 0;
            break;
        }
        case OP_DISPATCH_IND: {
            const p_dispatch_ind *d = a;
            VkBuffer ib;
            uint64_t io;
            uint32_t n[3];
            g_in_op = 1, g_rb_mark = g_nrb;
            // counts in placed memory: read by the GPU (a compute pass before may have written them); else here
            if (g_direct && d->ind % 4 == 0 && placed_buf(d->ind, 12, &ib, &io)) {
                rs_add(&g_hr, d->ind, 12);
                g_pl_direct++;
                op_dispatch(1, 1, 1, ib, io);
                g_in_op = 0;
                break;
            }
            uint8_t *fp;   // counts a dispatch earlier in this run wrote (forwarding): read by the GPU from its staging
            if (fwd_find(d->ind, 12, 4, &ib, &io, &fp)) {
                op_dispatch(1, 1, 1, ib, io);
                g_in_op = 0;
                break;
            }
            const uint8_t *p = cpu_src(d->ind, 12);
            if (p) memcpy(n, p, 12), op_dispatch(n[0], n[1], n[2], VK_NULL_HANDLE, 0);
            else {
                skip_dispatch(g_cs_fresh);
                g_cs_fresh = 0;
                if (!g_dispatch_skips++) rt_log("vk: first dispatch skipped (indirect counts not readable)");
            }
            g_in_op = 0;
            break;
        }
        case OP_BIND_VBUF: {
            const p_bind_vbuf *v = a;
            for (int i = 0; i < v->n && v->first + i < 16; i++) S.vb[v->first + i] = v->r[i];
            break;
        }
        case OP_COPY_STRIDE: S.copy_stride = ((const p_copy_stride *)a)->stride; break;
        case OP_DRAW: case OP_DRAW_IDX:   // (g_in_op: a hazard wait inside keeps what the draw has staged)
            g_in_op = 1, g_rb_mark = g_nrb;
            depth_batch.start = h->op == OP_DRAW_IDX ? h : NULL;
            if (h->op != OP_DRAW_IDX || !predict_box(h, a))
                op_draw(h->op == OP_DRAW_IDX, a);
            if (depth_batch.committed) {
                S.ubo[NVN_SHADER_STAGE_VERTEX][1] = depth_batch.final;
                h = depth_batch.last;
            }
            if (depth_batch.range_last) h = depth_batch.range_last;
            depth_batch.range_last = NULL;
            depth_batch.start = NULL;
            depth_batch.n = depth_batch.committed = 0;
            g_in_op = 0;
            break;
        case OP_DRAW_IDX_IND: {   // FF: arguments {count, instances, first index, base vertex, base instance}, read here
            // (GPU-written ones are in guest memory by now: storage writes are copied back after their draw/dispatch,
            // and cpu_src waits for recorded work that writes them). UE5's GPU instance culling draws the first
            // scene's meshes this way; instances 0 = culled.
            const p_draw_idx_ind *d = a;
            const uint8_t *p = cpu_src(d->ind, 20);
            st.draws_ind++;
            if (!p) { st.skip_mem++; break; }
            uint32_t w[5];
            memcpy(w, p, 20);
            if (!w[0] || !w[1]) { st.draws_ind_empty++; break; }
            int isz = d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE ? 1 : d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4;
            p_draw_idx di = {d->prim, d->itype, (int32_t)w[0], (int32_t)w[3], (int32_t)w[4], (int32_t)w[1],
                             d->ibuf + (uint64_t)w[2] * (uint64_t)isz};
            g_in_op = 1, g_rb_mark = g_nrb;
            op_draw(1, &di);
            g_in_op = 0;
            break;
        }
        case OP_COPY_B2T:
            // Drain a load burst only between complete transfers outside a render pass.
            if (stage_active >= (24ull << 20) && g_recording && !S.rendering && !g_in_op && !g_occ_open) {
                cb_flush();
                cb_begin();
            }
            op_copy_b2t(a);
            break;
        case OP_COPY_T2B: op_copy_t2b(a); break;
        case OP_COPY_T2T: op_copy_t2t(a); break;
        case OP_CLEAR_TEX: op_clear_tex(a); break;
        case OP_BARRIER:
            if (S.rendering) end_rendering();
            break;
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_RENDER_COND:
            break;   // one pool each (ids are global here); conditional rendering is not evaluated
        default:
            if (h->op < OP_COUNT_ && !st.unhandled[h->op]++)
                rt_log("vk: op %s is not replayed yet (first of its kind)", nvn_op_name(h->op));
            break;
        }
    }
}

// ---------------------------------------------------------------- placed pools
// Where the device has no placed maps but imports host memory (VK_EXT_external_memory_host: Linux lavapipe), a pool's
// storage is imported as it is instead: the same sharing without a new mapping. The PS4's imports fail (-13).
//
// An NVN memory pool with host storage the GPU uses gets Vulkan memory mapped at the storage's own address
// (vkMapMemory2KHR, VK_MEMORY_MAP_PLACED_BIT_EXT, which replaces the mapping there), holding the bytes the storage held:
// the CPU keeps using the same addresses, the GPU reads and writes the same bytes through the pool's VkBuffer.
// The range is the pool rounded out to the placement unit (the larger of gfxp_place_unit and
// minPlacedMemoryMapAlignment): bytes of neighbours inside it are carried along. A pool whose range overlaps a placed
// one, is not all readable, or would pass FF_GFX_PLACED_MB (default 1024) of placed memory keeps the copying path.
//
// The runtime's own backing of the range: with RT_HAVE_MEM_GUEST_REBIND (memory.c), mem_guest_rebind gives it back
// and keeps the range committed and readable while it is placed, mem_guest_unbind backs it again at the end. Without
// it the placed mapping simply replaces the runtime's (Linux: anonymous pages, dropped; PS4: the direct memory pages
// stay allocated to the runtime until it decommits the range, and the bytes restored at the end are fresh direct
// memory, see gfx_platform_ps4.c).
typedef struct { VkDeviceMemory mem; uint64_t a; VkResult r; void *at; } PlaceCtx;

static int place_map(void *c_) {
    PlaceCtx *c = c_;
    VkMemoryMapPlacedInfoEXT pi = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, NULL, (void *)(uintptr_t)c->a};
    VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, &pi, VK_MEMORY_MAP_PLACED_BIT_EXT, c->mem, 0,
                             VK_WHOLE_SIZE};
    c->at = NULL;
    c->r = p_map2(g.dev, &mi, &c->at);
    if (c->r == VK_SUCCESS && c->at != (void *)(uintptr_t)c->a) {   // (a driver that ignored the placement)
        VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, NULL, 0, c->mem};
        p_unmap2(g.dev, &ui);
        c->r = VK_ERROR_MEMORY_MAP_FAILED;
    }
    return c->r == VK_SUCCESS;
}

static void place_unmap(void *c_) {
    PlaceCtx *c = c_;
    VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, NULL,
                               dx.unmap_reserve ? VK_MEMORY_UNMAP_RESERVE_BIT_EXT : 0, c->mem};
    c->r = p_unmap2(g.dev, &ui);
}

static uint64_t placed_budget(void) {
    static uint64_t b;
    if (!b) {
        const char *e = ff_cfg("gfx_placed_mb", NULL);
        b = (e && atoi(e) > 0 ? (uint64_t)atoi(e) : 1024) << 20;
    }
    return b;
}

static void place_pool(const pool_t *p) {
    uint64_t G = gfxp_place_unit();
    if (dx.placed_align > G) G = dx.placed_align;
    uint64_t a = (uintptr_t)p->mem & ~(G - 1), e = ((uintptr_t)p->mem + p->size + G - 1) & ~(G - 1), n = e - a;
    const char *why = NULL;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    int i = placed_find(a);
    if (g_pl_bytes + n > placed_budget()) why = "over FF_GFX_PLACED_MB";
    else if ((i >= 0 && g_pl[i].a + g_pl[i].n > a) || (i + 1 < g_npl && g_pl[i + 1].a < e)) why = "overlaps a placed pool";
    else if (!mem_guest_readable(a, n)) why = "not all readable";
    VkExternalMemoryBufferCreateInfo ebi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!why && dx.import &&
        p_host_props(g.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)a, &hp) != VK_SUCCESS)
        why = "vkGetMemoryHostPointerPropertiesEXT failed";
    if (!why) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, dx.import ? &ebi : NULL, 0, n,
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
        if (vkCreateBuffer(g.dev, &bci, NULL, &buf) != VK_SUCCESS) why = "vkCreateBuffer failed";
    }
    if (!why) {
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g.dev, buf, &mr);
        // the CPU reads pools too: cached host memory first (the PS4's onion types), then any host-visible coherent
        static const VkMemoryPropertyFlags pref[2] = {
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        if (mr.size > n) why = "the buffer needs more memory than the range";
        VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL,
                                                VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)a};
        VkResult last = VK_SUCCESS;
        for (int k = 0; !why && k < 2 && !mem; k++) {
            uint32_t bits = mr.memoryTypeBits & (dx.import ? hp.memoryTypeBits : ~0u);
            for (int t; (t = pick_memory(bits, pref[k])) >= 0 && !mem; bits &= ~(1u << t)) {
                VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, dx.import ? &imp : NULL, n, (uint32_t)t};
                if ((last = vkAllocateMemory(g.dev, &mai, NULL, &mem)) != VK_SUCCESS) mem = VK_NULL_HANDLE;
            }
        }
        if (!mem && last != VK_SUCCESS) rt_log("vk: vkAllocateMemory for a placed pool: %d", (int)last);
        if (!why && !mem) why = "no host-visible memory for it";
        if (!why && vkBindBufferMemory(g.dev, buf, mem, 0) != VK_SUCCESS) why = "vkBindBufferMemory failed";
    }
    if (!why && !dx.import) {
        // the storage's bytes into the new memory through an ordinary map, then the placed map over the storage
        void *tmp = NULL;
        if (vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, &tmp) != VK_SUCCESS) why = "vkMapMemory failed";
        else {
            memcpy(tmp, (const void *)(uintptr_t)a, n);
            vkUnmapMemory(g.dev, mem);
            PlaceCtx c = {mem, a, VK_SUCCESS, NULL};
#ifdef RT_HAVE_MEM_GUEST_REBIND
            int ok = mem_guest_rebind(a, n, place_map, &c);
#else
            int ok = place_map(&c);
#endif
            if (!ok) {
                why = "the placed map failed";
                rt_log("vk: placed map of %#llx+%#llx: %d", (unsigned long long)a, (unsigned long long)n, (int)c.r);
            }
        }
    }
    if (why) {
        if (mem) vkFreeMemory(g.dev, mem, NULL);
        if (buf) vkDestroyBuffer(g.dev, buf, NULL);
        if (!g_pl_refused++ || g_pl_refused % 64 == 0)
            rt_log("vk: pool %p+%#llx (flags %#x) keeps the copying path: %s (%llu such pools so far)", (void *)p->mem,
                   (unsigned long long)p->size, p->flags, why, (unsigned long long)g_pl_refused);
        return;
    }
    if (g_npl == g_cappl) g_pl = realloc(g_pl, sizeof *g_pl * (size_t)(g_cappl = g_cappl ? g_cappl * 2 : 64));
    i++;
    memmove(&g_pl[i + 1], &g_pl[i], sizeof *g_pl * (size_t)(g_npl - i));
    g_pl[i] = (Placed){a, n, mem, buf, (uint64_t)(uintptr_t)p};
    g_npl++;
    g_pl_bytes += n;
    if (g_pl_bytes > g_pl_peak) g_pl_peak = g_pl_bytes;
    if (!g_pl_made++)
        rt_log("vk: first placed pool %#llx+%#llx (pool %p+%#llx, flags %#x)", (unsigned long long)a,
               (unsigned long long)n, (void *)p->mem, (unsigned long long)p->size, p->flags);
}

static void unplace_pool(const pool_t *p) {
    int i;
    for (i = 0; i < g_npl && g_pl[i].pool != (uint64_t)(uintptr_t)p; i++) {}
    if (i == g_npl) return;
    Placed x = g_pl[i];
    memmove(&g_pl[i], &g_pl[i + 1], sizeof *g_pl * (size_t)(g_npl - i - 1));
    g_npl--;
    g_pl_bytes -= x.n;
    if (dx.import) {   // imported: the memory stays the runtime's
        vkDestroyBuffer(g.dev, x.buf, NULL);
        vkFreeMemory(g.dev, x.mem, NULL);
        return;
    }
    // the bytes out, the placed map off, the runtime's kind of memory back with the bytes
    PlaceCtx c = {x.mem, x.a, VK_SUCCESS, NULL};
#ifdef RT_HAVE_MEM_GUEST_REBIND
    mem_guest_unbind(x.a, x.n, place_unmap, &c);   // (keeps the bytes itself: no copy of the pool on the heap)
    vkDestroyBuffer(g.dev, x.buf, NULL);
    vkFreeMemory(g.dev, x.mem, NULL);
    return;
#else
    uint8_t *keep = malloc(x.n);
    if (keep) memcpy(keep, (const void *)(uintptr_t)x.a, x.n);
    place_unmap(&c);
    if (!gfxp_guest_back(x.a, x.n)) rt_fatal("vk: guest memory %#llx+%#llx cannot be backed again after its pool",
                                             (unsigned long long)x.a, (unsigned long long)x.n);
    if (keep) memcpy((void *)(uintptr_t)x.a, keep, x.n);
    else rt_log("vk: out of memory: the bytes of pool %#llx+%#llx are lost", (unsigned long long)x.a,
                (unsigned long long)x.n);
    free(keep);
    vkDestroyBuffer(g.dev, x.buf, NULL);
    vkFreeMemory(g.dev, x.mem, NULL);
#endif
}

// ---------------------------------------------------------------- GfxBackend
static int pool_placeable(const pool_t *p) {
    return p->mem && p->size && !nvn_gpu_only((uintptr_t)p->mem) && !(p->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS);
}
static int be_pool_init(pool_t *p) {
    if (!pool_placeable(p)) return 1;
    plat_mutex_lock(&g_lock);
    device_up();
    if (dx.placed || dx.import) place_pool(p);
    plat_mutex_unlock(&g_lock);
    return 1;
}
static void be_pool_fini(pool_t *p) {
    if (!g_up || !pool_placeable(p)) return;
    plat_mutex_lock(&g_lock);
    if (g_npl) {
        cb_flush();   // (nothing is recording between submissions; for safety)
        unplace_pool(p);
    }
    plat_mutex_unlock(&g_lock);
}
static int be_pool_map_virtual(pool_t *v, int n, const void *r) {
    (void)v, (void)n, (void)r;
    LOG_ONCE("vk: virtual pool mappings are accepted but not resolved (GPU-window data reads as missing)");
    return 1;
}
// Removal from open addressing: take the entry out, put the rest of its cluster back, destroy the image.
static void tex_remove(VTex **s) {
    VTex *dead = *s;
    *s = NULL;
    g_tex_n--;
    uint32_t i = (uint32_t)(s - g_tex);
    for (uint32_t j = (i + 1) & (g_tex_cap - 1); g_tex[j]; j = (j + 1) & (g_tex_cap - 1)) {
        VTex *e = g_tex[j];
        g_tex[j] = NULL;
        *tex_slot(e->addr, &e->desc) = e;
    }
    for (int k = 0; k < 8; k++) if (S.ct[k] == dead) S.ct[k] = NULL;
    if (S.dt == dead) S.dt = NULL, g_key_rev++;
    tex_destroy(dead);
}

// FF: the images of textures the GPU only reads freed when direct memory runs low (the 01.14 / 01.15 consoles stopped
// with VK_ERROR_OUT_OF_DEVICE_MEMORY once the game's ~2.85 GiB and an image per texture it had ever drawn filled the
// 4.5 GiB). Only images made from the guest's storage that nothing on the GPU wrote since (no render target, copy,
// clear or storage binding) and that no draw used for a while: the next use makes the image again from the storage,
// as on first use. Runs at a present with nothing recording. FF_GFX_TRIM=0 off, 1 when the largest free block of direct
// memory is under FF_GFX_TRIM_LOW_MIB (default 384) or an image allocation failed (default), 2 always (a test of the
// remake path: every such image idle for 60 presents).
__attribute__((weak)) uint64_t plat_direct_free(void) { return ~0ull; }
static int tex_trim_cmp(const void *a, const void *b) {
    uint64_t x = (*(VTex *const *)a)->last_use, y = (*(VTex *const *)b)->last_use;
    return x < y ? -1 : x > y;
}
// Frees up to `want` bytes of images that can go without a trace, the longest unused first, with nothing recording:
//  - made from the guest's storage and not written by the GPU since: the next use makes them again;
//  - whose storage the GPU wrote through another image after their last use (UE's render target heap and texture
//    pools place new textures over dead ones): their contents were overwritten on the Switch.
// Images filled by copies or rendered and not taken over hold the only copy of their contents and stay.
static int tex_addr_cmp(const void *a, const void *b) {
    uint64_t x = (*(VTex *const *)a)->addr, y = (*(VTex *const *)b)->addr;
    return x < y ? -1 : x > y;
}
static uint64_t tex_evict(uint64_t want, uint64_t idle, uint64_t *count) {
    VTex **all = malloc((g_tex_n + 1) * 2 * sizeof *all), **c = all + g_tex_n + 1;
    if (!all) return 0;
    uint32_t na = 0, n = 0;
    uint64_t maxspan = 0;
    memset(g_mem_kind, 0, sizeof g_mem_kind);
    for (uint32_t i = 0; i < g_tex_cap; i++) {
        VTex *v = g_tex[i];
        if (!v || !v->img) continue;
        int k = v->by_rt ? 2 : v->by_copy ? 1 : v->by_shader ? 4 : v->from_guest ? 0 : 3;   // (the "mem:" line)
        g_mem_kind[k][0]++, g_mem_kind[k][1] += v->bytes;
        if (v->last_use + 300 < st.presents) g_mem_kind[k][2] += v->bytes;
        if (v->span > maxspan) maxspan = v->span;
        all[na++] = v;
    }
    // FF_GFX_TRIM_OVER=1: also images whose storage another image took over. Off: it freed nothing in any run so far, and
    // "written" is noted when a copy is asked for or a depth buffer bound, not when something is written.
    static int over = -1;
    if (over < 0) { const char *e = plat_getenv("FF_GFX_TRIM_OVER"); over = e && *e == '1'; }
    if (over) qsort(all, na, sizeof *all, tex_addr_cmp);
    g_over_n = g_over_bytes = 0;
    for (uint32_t i = 0; i < na; i++) {
        VTex *v = all[i];
        if (v->last_use + idle >= st.presents) continue;
        int go = v->from_guest && !v->gpu_written && v->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
        if (over && !go && v->last_use + 30 < st.presents) {
            for (uint32_t j = i + 1; !go && j < na && all[j]->addr < v->addr + v->span; j++)
                go = all[j]->write_at > v->last_use + 1;
            for (uint32_t j = i; !go && j-- > 0 && all[j]->addr + maxspan > v->addr;)
                go = all[j]->write_at > v->last_use + 1 && all[j]->addr + all[j]->span > v->addr;
            if (go) g_over_n++, g_over_bytes += v->bytes;
        }
        if (go) c[n++] = v;
    }
    g_trim_scans++, g_trim_last_cand = n;
    uint64_t got = 0, k = 0;
    if (n && g_recording) cb_flush();   // (nothing of these is in a recording then; the GPU is done with them)
    qsort(c, n, sizeof *c, tex_trim_cmp);
    for (uint32_t i = 0; i < n && got < want; i++) {
        got += c[i]->bytes, k++;
        tex_remove(tex_slot(c[i]->addr, &c[i]->desc));
    }
    free(all);
    g_trim_runs += k != 0, g_trim_n += k, g_trim_bytes += got;
    *count = k;
    return got;
}

// Memory the back end can do without, held for the driver's own needs (shader code, descriptor pools, command buffers:
// their failures are fatal), which take it when the system has none (ac_ps4_app_give), and for staging and the guest
// when nothing else can be freed. Never for an image, which can wait. Taken again when there is room.
#define BALLAST (24ull << 20)
static VkDeviceMemory g_ballast;
static void ballast_take(void) {
    int t = pick_memory(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory m;
    if (!g_ballast && t >= 0 && dev_alloc(BALLAST, (uint32_t)t, &m) == VK_SUCCESS) __atomic_store_n(&g_ballast, m, __ATOMIC_RELEASE);
}
static int ballast_give(void) {
    VkDeviceMemory m = __atomic_exchange_n(&g_ballast, VK_NULL_HANDLE, __ATOMIC_ACQ_REL);
    if (!m) return 0;
    dev_free(m, BALLAST);
    return 1;
}
// The driver found no memory for an object of its own (ac_drm_bo_alloc in FFRL's copy of it; any thread that calls Vulkan)
int ac_ps4_app_give(void) { return !t_own_alloc && ((fs_cache_give && fs_cache_give(~0ull)) || ballast_give()); }

// An allocation was refused: runs what is recorded (the driver's freed buffers wait for the GPU), then frees images as
// above and empty blocks, and for staging the ballast (an image would only take it from the driver's objects it is kept
// for). 1 when the GPU has run everything recorded so far. Inside a draw or dispatch its own staging and descriptor sets
// stay valid, else the arenas are given back (as in cb_sync).
static int mem_recover(uint64_t want, int for_staging) {
    static int busy;
    static uint64_t logged;
    if (busy || g_in_run) return 0;
    busy = 1;
    int rec = g_recording;
    uint64_t n = 0, got = 0;
    if (rec && g_in_op) cb_run();
    else if (rec) cb_flush();
    g_recovers++;
    if (for_staging) ballast_give();
    if (g_tex && !dg_rec) got = tex_evict(want + (32ull << 20), 2, &n);
    imem_trim_empty(0);
    if (rec) cb_begin();
    if (logged++ < 20 || logged % 100 == 0)
        rt_log("vk: %.1f MiB did not fit: ran the recorded work, freed %llu images (%.1f MiB); images live %llu (%.1f MiB)",
               want / 1048576.0, (unsigned long long)n, got / 1048576.0, (unsigned long long)g_img_live,
               g_img_live_bytes / 1048576.0);
    busy = 0;
    return 1;
}

// texture_pool_mib=n (FF_TEXTURE_POOL_MIB; 0, the default: the game's own 700): UE's texture streaming pool. The device
// profile in the pak sets r.Streaming.PoolSize to 700 and the pool lives in guest memory. The value is changed in place:
// the cvar's object is behind its static reference in main's data, and the engine's own copy in bytes is next to it.
// Both are checked against 700 first, so another build of the game is left alone.
#define FF_CVAR_POOL_SIZE 0x7008C21668ull      // TAutoConsoleVariable<int32>: the object, then its two values
#define FF_TEXTURE_POOL_BYTES 0x7008ADAD48ull  // GTexturePoolSize (int64)
static void texture_pool_cap(void) {
    int mib = ff_cfg_int("texture_pool_mib", 0);
    if (mib < 100 || mib >= 700 || st.presents % 30 || !plat_readable(FF_CVAR_POOL_SIZE, 16)) return;
    uint64_t obj = *(const uint64_t *)FF_CVAR_POOL_SIZE, val = *(const uint64_t *)(FF_CVAR_POOL_SIZE + 8);
    if (!obj || val != obj + 0x50 || (val & 7) || !plat_readable(val, 8)) return;
    int32_t *v = (int32_t *)(uintptr_t)val;
    int64_t *b = (int64_t *)FF_TEXTURE_POOL_BYTES;
    int did = 0;
    for (int i = 0; i < 2; i++)
        if (__atomic_load_n(&v[i], __ATOMIC_RELAXED) == 700) __atomic_store_n(&v[i], mib, __ATOMIC_RELAXED), did = 1;
    if (plat_readable(FF_TEXTURE_POOL_BYTES, 8) && __atomic_load_n(b, __ATOMIC_RELAXED) == 700ll << 20)
        __atomic_store_n(b, (int64_t)mib << 20, __ATOMIC_RELAXED), did = 1;
    if (did) rt_log("vk: the game's texture streaming pool: %d MiB instead of 700 (texture_pool_mib)", mib);
}

__attribute__((weak)) int plat_direct_low(void) { return 0; }   // how often the guest found no memory so far
__attribute__((weak)) void plat_direct_rearm(void) {}
static int g_low_seen;   // plat_direct_low() at the last tex_trim
extern uint64_t ac_ps4_release_quarantine(uint64_t *waiting) __attribute__((weak));   // (the PS4's driver, FFRL's copy)
// With a smaller largest free block than CACHE_ROOM the RomFS cache shrinks: the kit adds a heap to a full one only while
// 192 MiB and the new heap (16 MiB and more) fit in that block. From CACHE_GROW on a segment (32 MiB) comes back. The
// console's logs settle at 404 MiB without the cache: 244 MiB with all 160 MiB of it, so not much higher than this.
#define CACHE_ROOM (224ull << 20)
#define CACHE_GROW (320ull << 20)
static void tex_trim(void) {
    static int mode = -1;
    static uint64_t low;
    if (mode < 0) {
        const char *e = plat_getenv("FF_GFX_TRIM");
        mode = e && *e ? atoi(e) : 1;
        e = plat_getenv("FF_GFX_TRIM_LOW_MIB");
        low = (uint64_t)(e && *e ? atoi(e) : 384) << 20;
    }
    if (!mode || !g_tex || dg_rec) return;   // (an open render pass ends at the cb_flush below)
    uint64_t room = mode == 2 ? 0 : plat_direct_free(), avail = room;
    int lows = plat_direct_low(), guest = lows != g_low_seen, failed = g_img_fail != g_trim_fail_seen || guest;
    // The RomFS cache goes first, a part per present (the images are trimmed as if it were free memory), all of it when
    // something found no memory: then nothing else has to go at this present.
    if (mode == 1 && fs_cache_bytes && fs_cache_bytes() && (failed || room < CACHE_ROOM)) {
        uint64_t back = fs_cache_give(failed ? ~0ull : 1);
        rt_log("vk: direct memory low (largest free block %llu MiB%s): %llu MiB back from the RomFS cache, %llu MiB kept",
               (unsigned long long)(room >> 20), failed ? ", an allocation failed" : "", (unsigned long long)(back >> 20),
               (unsigned long long)(fs_cache_bytes() >> 20));
        if (failed && back) {
            g_low_seen = lows, g_trim_fail_seen = g_img_fail;
            plat_direct_rearm();
            return;
        }
        avail = room = plat_direct_free();
    }
    if (avail != ~0ull) avail += g_ib_bytes - g_ib_used;   // (holes in the image blocks: room for small images only)
    if (avail != ~0ull && mode == 1 && fs_cache_bytes) avail += fs_cache_bytes();
    g_low_seen = lows;
    if (mode == 1 && avail >= low && !failed) {
        if (room != ~0ull && room >= CACHE_GROW && !(st.presents % 300) && fs_cache_grow && fs_cache_grow())
            rt_log("vk: %llu MiB of direct memory free: the RomFS cache is %llu MiB again", (unsigned long long)(room >> 20),
                   (unsigned long long)(fs_cache_bytes() >> 20));
        if (!g_ballast && room >= (128ull << 20)) ballast_take();
        plat_direct_rearm();
        return;
    }
    static uint64_t rest_until;   // 30 presents between trims
    if (mode == 1 && !failed && st.presents < rest_until) return;
    g_trim_fail_seen = g_img_fail;
    uint64_t want = mode == 2 ? ~0ull : (avail < low + (128ull << 20) ? low + (128ull << 20) - avail : 0);
    if (failed && want < (64ull << 20)) want = 64ull << 20;
    uint64_t k = 0, got = tex_evict(want, mode == 2 ? 60 : 30, &k);   // (idle: 1 s at 30 fps)
    if (guest && got < (16ull << 20)) {   // a page fault waits and would end the game: what was drawn a moment ago too
        uint64_t k2 = 0;
        got += tex_evict((32ull << 20) - got, 2, &k2);
        k += k2;
    }
    imem_trim_empty(failed ? 0 : 1);
    if (guest && got < (16ull << 20)) ballast_give();
    // What was freed waits in the driver's quarantine (up to 96 MiB), where a guest page fault cannot get it
    if (ac_ps4_release_quarantine && (guest || room < (64ull << 20))) {
        uint64_t left = 0, back = ac_ps4_release_quarantine(&left);
        if (guest && left) {   // (some of it is of a submission the GPU still runs, such as this present's)
            vkQueueWaitIdle(g.queue);
            back += ac_ps4_release_quarantine(&left);
        }
        g_quarantine_back += back;
    }
    static int said;
    if (guest && (said++ < 20 || !(said & (said - 1))))
        rt_log("vk: the guest ran out of direct memory (%d so far): freed %llu images (%.1f MiB), reserve %s", lows,
               (unsigned long long)k, got / 1048576.0, g_ballast ? "kept" : "given");
    plat_direct_rearm();
    rest_until = st.presents + 30;
    static uint64_t logged_at;
    if (mode == 1 && k && (!logged_at || st.presents >= logged_at + 300 || failed) && (logged_at = st.presents))
        rt_log("vk: direct memory low (largest free block %llu MiB%s): freed %llu idle texture images (%.1f MiB) of %llu "
               "candidates; images live %llu (%.1f MiB)", (unsigned long long)(avail >> 20),
               failed ? ", an allocation failed" : "", (unsigned long long)k, got / 1048576.0,
               (unsigned long long)g_trim_last_cand, (unsigned long long)g_img_live, g_img_live_bytes / 1048576.0);
}

static void be_texture_release(const tex_t *t) {
    if (!t || !g_up) return;
    plat_mutex_lock(&g_lock);
    if (dg_rec) dg_tex_release(t);   // diag
    if (!g_recording) {
        VTex **s = tex_slot((uintptr_t)t->mem, &t->d);
        if (*s) tex_remove(s);
    }
    plat_mutex_unlock(&g_lock);
}
static void be_program_release(const prog_t *p) { (void)p; }

// Every previous submit has completed under g_lock. These commands only edit
// replay state, report CPU timestamps or terminate an already closed pass.
// Reject unknown operations and sample reports before touching any state.
static int metadata_only(const uint64_t *handles, int n) {
    if (g_recording || S.rendering || g_ndef || dg_rec || trace_on()) return 0;
    for (int i = 0; i < n; i++) {
        for (const op_hdr *h = nvn_op_first(handles[i]); h->op != OP_END; h = nvn_op_next(h)) {
            switch (h->op) {
            case OP_BEGIN: case OP_FENCE_SYNC: case OP_BARRIER:
            case OP_SET_RT: case OP_VIEWPORTS: case OP_DEPTH_RANGE:
            case OP_SCISSOR: case OP_BIND_STATE:
                break;
            case OP_REPORT_COUNTER:
                if (((const p_report_counter *)nvn_op_payload(h))->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) return 0;
                break;
            default: return 0;
            }
        }
    }
    return 1;
}

static void submit_run(const uint64_t *handles, int n, uint64_t fence) {
    plat_mutex_lock(&g_lock);
    uint64_t t_in = plat_now_ns(), w_in = ff_perf.gpu_wait_ns;
    perf_note_submit_thread();
    device_up();
    const tex_t *keep[9];
    int nkeep = 0;
    if (S.has_rt) {
        for (int i = 0; i < S.rt.n && i < 8; i++) if (S.rt.color[i]) keep[nkeep++] = S.rt.color[i];
        if (S.rt.depth) keep[nkeep++] = S.rt.depth;
    }
    nvn_pins_sweep(nvn_submit_count(), keep, nkeep);
    if (!S.state_init) state_defaults();
    g_nskip = 0;   // (skipped dispatches' storage: per submission)
    g_cs_fresh = 0;
    if (dg_rec) dg_submit_begin(handles, n);   // diag: a frame capture records the submission
    int cpu_only = metadata_only(handles, n);
    if (!cpu_only) cb_begin();
    for (int i = 0; i < n; i++) replay(handles[i], 0);
    if (cpu_only) {
        // Publish counter writes in order before advancing the same fence below.
        for (int i = 0; i < g_ndef; i++) cpu_effect(g_def[i].op, g_def[i].a);
        g_ndef = 0;
        ff_perf.cpu_submits++;
    } else {
        end_rendering();
        cb_flush();
    }
    if (dg_rec) dg_submit_end();   // diag: and the guest memory it read
    st.submits++;
    ff_perf.submits++;
    ff_perf.replay_ns += (plat_now_ns() - t_in) - (ff_perf.gpu_wait_ns - w_in);
    __atomic_store_n(&g_fence_value, fence, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_lock);
}
static uint64_t g_fence_issued;   // the newest value handed out; g_fence_value: the newest one done
static uint64_t be_submit(const uint64_t *handles, int n) {   // on the calling thread, done at return
    uint64_t v = __atomic_add_fetch(&g_fence_issued, 1, __ATOMIC_ACQ_REL);
    submit_run(handles, n, v);
    return v;
}
static int be_fence_wait(uint64_t value, uint64_t timeout_ns) { return rq_wait_fence(value, timeout_ns); }
static uint64_t be_fence_done(void) { return __atomic_load_n(&g_fence_value, __ATOMIC_ACQUIRE); }

// ---- PNG files (stored deflate blocks: no compression library)
static uint32_t crc_table[256];
static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t x = i;
            for (int k = 0; k < 8; k++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1;
            crc_table[i] = x;
        }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return ~c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = (uint8_t)v; }

static int png_write(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    uint64_t raw = (uint64_t)h * (1 + 4ull * w);
    uint64_t nblocks = (raw + 65534) / 65535;
    uint64_t zlen = 2 + raw + 5 * nblocks + 4;
    uint64_t total = 8 + 25 + 12 + zlen + 12;
    uint8_t *f = malloc(total), *p = f;
    if (!f) return 0;
    memcpy(p, "\x89PNG\r\n\x1a\n", 8), p += 8;
    be32(p, 13), memcpy(p + 4, "IHDR", 4), be32(p + 8, w), be32(p + 12, h);
    p[16] = 8, p[17] = 6, p[18] = 0, p[19] = 0, p[20] = 0;
    be32(p + 21, crc32_update(0, p + 4, 17)), p += 25;
    be32(p, (uint32_t)zlen), memcpy(p + 4, "IDAT", 4);
    uint8_t *z = p + 8, *q = z;
    *q++ = 0x78, *q++ = 0x01;
    uint32_t a = 1, b = 0;
    uint64_t left = raw, row = 0, col = 0;   // bytes of the filtered image stream: per row a 0 filter byte then RGBA
    while (left) {
        uint32_t n = left > 65535 ? 65535 : (uint32_t)left;
        left -= n;
        *q++ = left ? 0 : 1, *q++ = (uint8_t)n, *q++ = (uint8_t)(n >> 8), *q++ = (uint8_t)~n, *q++ = (uint8_t)(~n >> 8);
        for (uint32_t i = 0; i < n; i++) {
            uint8_t byte = col == 0 ? 0 : rgba[row * 4ull * w + col - 1];
            if (++col == 1 + 4ull * w) col = 0, row++;
            *q++ = byte;
            a = (a + byte) % 65521, b = (b + a) % 65521;
        }
    }
    be32(q, b << 16 | a), q += 4;
    be32(q, crc32_update(0, p + 4, (size_t)(q - (p + 4)))), q += 4;
    p = q;
    be32(p, 0), memcpy(p + 4, "IEND", 4), be32(p + 8, crc32_update(0, p + 4, 4)), p += 12;
    PlatFile *fh = plat_open(path, 1);
    int ok = fh && plat_pwrite(fh, f, (uint64_t)(p - f), 0) == (int64_t)(p - f);
    if (fh) plat_close(fh);
    free(f);
    return ok;
}

// The texture read back as RGBA8 through a blit (any colour format the device blits from); NULL if it cannot be.
static uint8_t *read_rgba8(VTex *v, uint32_t *ow, uint32_t *oh) {
    uint32_t w = v->w ? v->w : 1, h = v->h ? v->h : 1;
    if (v->aspect != VK_IMAGE_ASPECT_COLOR_BIT || v->samples > 1) return NULL;
    static VkImage tmp;
    static VkDeviceMemory tmpm;
    static uint32_t tw, th;
    if (tmp && (tw != w || th != h)) {
        if (g_in_op) cb_run();
        else cb_flush();
        vkDestroyImage(g.dev, tmp, NULL);
        vkFreeMemory(g.dev, tmpm, NULL);
        tmp = VK_NULL_HANDLE;
    }
    int fresh = 0;
    if (!tmp) {
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = (VkExtent3D){w, h, 1};
        ici.mipLevels = ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VKCHECK(vkCreateImage(g.dev, &ici, NULL, &tmp));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, tmp, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                    (uint32_t)pick_memory(mr.memoryTypeBits, 0)};
        VKCHECK(vkAllocateMemory(g.dev, &mai, NULL, &tmpm));
        VKCHECK(vkBindImageMemory(g.dev, tmp, tmpm, 0));
        tw = w, th = h, fresh = 1;
    }
    cb_begin();
    if (fresh) {
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                                   VK_QUEUE_FAMILY_IGNORED, tmp, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                             NULL, 1, &ib);
    }
    barrier();
    if (v->blit_src) {
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
        vkCmdBlitImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, tmp, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    } else {
        LOG_ONCE("vk: format %#x cannot be blitted for the frame dump", v->fmt);
        return NULL;
    }
    barrier();
    VkBuffer buf;
    uint64_t off;
    uint8_t *p = stage((uint64_t)w * h * 4, &buf, &off);
    VkBufferImageCopy bic = {off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(g_cb, tmp, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &bic);
    uint8_t *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    dg_read_staged(out, p, (uint64_t)w * h * 4);   // diag: runs and copies now (a readback_add inside a draw ran after the free)
    *ow = w, *oh = h;
    return out;
}

static void be_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    (void)at_ns;   // (a window's FIFO swapchain paces presents itself)
    __atomic_fetch_add(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
    plat_mutex_lock(&g_lock);
    uint64_t t_in = plat_now_ns(), w_in = ff_perf.gpu_wait_ns;
    perf_note_present_thread();
    perf_frame();
    dg_present(t, crop);   // diag: frame times, freeze watchdog, frame capture steps, GPU pass timing, inspector
    if (t) perf_present_size(crop && crop[2] > 0 ? (uint32_t)crop[2] : t->d.width, crop && crop[3] > 0 ? (uint32_t)crop[3] : t->d.height);
    device_up();
    occ_ordinal = 0;
    occ_fresh = 0;
    uint64_t n = ++st.presents;
    static int first = -1, every;
    static const char *dir;
    if (first < 0) {   // frame files: 5 first and every 60th by default, none by default with a window
        const char *e = plat_getenv("FF_GFX_DUMP_FIRST");
        first = e ? atoi(e) : dx.window ? 0 : 5;
        e = plat_getenv("FF_GFX_DUMP_EVERY");
        every = e ? atoi(e) : dx.window ? 0 : 60;
        dir = plat_getenv("FF_GFX_DUMP_DIR");
        if (!dir) dir = "build/live-linux/frames";
        if (first > 0 || every > 0) plat_mkdir_p(dir);
    }
    if (dx.window) {
        VTex *v = tex_get(t);
        cb_flush();   // (an image made just now has its upload recorded)
        if (v && v->aspect == VK_IMAGE_ASPECT_COLOR_BIT && v->samples <= 1 && v->blit_src) {
            if (!gfxp_window_present(v->img, v->tf.vk, v->w, v->h, crop)) st.window_fail++;
        } else if (!st.window_fail++) {
            rt_log("vk: present %llu: the window texture (format %#x) cannot be blitted to the window",
                   (unsigned long long)n, t->d.format);
        }
    }
    texture_pool_cap();
    tex_trim();
    if ((int64_t)n <= first || (every > 0 && n % (uint64_t)every == 0)) {
        VTex *v = tex_get(t);
        uint32_t w = 0, h = 0;
        uint8_t *px = v ? read_rgba8(v, &w, &h) : NULL;
        if (px) {
            // how much is on it: distinct colours over a 64x64 grid of samples, and the non-black share
            uint32_t seen[4096], ns = 0, lit = 0, total = 0;
            for (uint32_t y = 0; y < 64; y++)
                for (uint32_t x = 0; x < 64; x++) {
                    const uint8_t *q = px + ((uint64_t)(y * h / 64) * w + x * w / 64) * 4;
                    uint32_t cval = (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16;
                    total++;
                    lit += cval != 0;
                    uint32_t k = 0;
                    while (k < ns && seen[k] != cval) k++;
                    if (k == ns && ns < 4096) seen[ns++] = cval;
                }
            char path[512];
            snprintf(path, sizeof path, "%s/frame_%05llu.png", dir, (unsigned long long)n);
            for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;   // the display ignores alpha
            int ok = png_write(path, px, w, h);
            st.dumps++;
            gs_stats_log();
            rt_log("vk: present %llu: %ux%u format %#x -> %s%s (%u distinct colours in 4096 samples, %u%% not black; "
                   "%llu draws, %llu drawn (%llu with the game's shaders), %llu dispatches run, %llu clears, %llu copies so far)",
                   (unsigned long long)n, w, h, t->d.format, path, ok ? "" : " (write failed)", ns, lit * 100 / total,
                   (unsigned long long)st.draws, (unsigned long long)st.draws_done, (unsigned long long)g_real_draws,
                   (unsigned long long)g_real_dispatches, (unsigned long long)st.clears, (unsigned long long)st.copies);
            free(px);
        } else {
            rt_log("vk: present %llu: the window texture (format %#x) cannot be read back", (unsigned long long)n,
                   t->d.format);
        }
    }
    ff_perf.present_ns += (plat_now_ns() - t_in) - (ff_perf.gpu_wait_ns - w_in);   // (its GPU waits count as such)
    plat_mutex_unlock(&g_lock);
}

// FF_GFX_PASS_DUMP=<present>[,<frames>] (default 1 frame; t<seconds> instead of <present>: the frames after that many
// seconds of running): every render pass of the frames that end with presents <present>.. is written when it ends, each colour target as <FF_GFX_DUMP_DIR>/pass_<present>_<pass>_c<target>.png
// (mip 0 / layer 0 blitted to RGBA8: float targets clamp to 0..1), with a log line per pass: targets, size, format,
// view level and layer, draws with the game's shaders, non-black share. For finding the pass where an image goes wrong.
static int pd_init;
static uint64_t pd_from, pd_to, pd_nframes, pd_t0;
static double pd_at = -1;
static const char *pd_dir;
static int pd_frame_on(void) {   // the frame being recorded is one FF_GFX_PASS_DUMP writes
    if (!pd_init) {
        pd_init = 1;
        const char *e = plat_getenv("FF_GFX_PASS_DUMP");
        if (e && *e) {
            char *q;
            if (*e == 't') pd_at = strtod(e + 1, &q), pd_from = 0, pd_t0 = plat_now_ns();   // t<seconds>: the frames after it
            else pd_from = strtoull(e, &q, 10);
            pd_nframes = *q == ',' ? strtoull(q + 1, NULL, 10) : 1;
            if (!pd_nframes) pd_nframes = 1;
            pd_to = pd_from + pd_nframes;
            pd_dir = plat_getenv("FF_GFX_DUMP_DIR");
            if (!pd_dir) pd_dir = "build/live-linux/frames";
            plat_mkdir_p(pd_dir);
        }
    }
    uint64_t frame = st.presents + 1;
    if (pd_at >= 0 && !pd_from && (double)(plat_now_ns() - pd_t0) / 1e9 >= pd_at) pd_from = frame + 1, pd_to = pd_from + pd_nframes;
    return pd_from && frame >= pd_from && frame < pd_to;
}

static void pass_dump(void) {
    static uint32_t pass;
    if (!pd_frame_on() || g_in_run) return;
    const char *dir = pd_dir;
    uint64_t frame = st.presents + 1;
    static uint64_t last_frame;
    if (frame != last_frame) last_frame = frame, pass = 0;
    pass++;
    for (int i = 0; i < S.ncolor; i++) {
        VTex *v = S.ct[i];
        if (!v) continue;
        uint32_t lv, ly, nl, w = 0, h = 0;
        view_of(&S.rt.cview[i], S.rt.has_cview[i], &lv, &ly, &nl);
        uint8_t *px = read_rgba8(v, &w, &h);
        uint64_t lit = 0, sum[3] = {0};
        char path[512];
        snprintf(path, sizeof path, "%s/pass_%05llu_%03u_c%d.png", dir, (unsigned long long)frame, pass, i);
        if (px) {
            for (uint64_t k = 0; k < (uint64_t)w * h; k++) {
                const uint8_t *q = px + k * 4;
                lit += (q[0] | q[1] | q[2]) != 0;
                sum[0] += q[0], sum[1] += q[1], sum[2] += q[2];
                px[k * 4 + 3] = 255;
            }
            png_write(path, px, w, h);
            free(px);
        }
        uint64_t n = (uint64_t)w * h ? (uint64_t)w * h : 1;
        rt_log("vk: pass dump %llu.%u c%d: %#llx %ux%ux%u target %d layers %u fmt %#x (vk %d) view lv %u ly %u nl %u, "
               "pass %ux%u x%u, %u draws%s: %s (%llu%% not black, mean rgb %llu %llu %llu)", (unsigned long long)frame, pass,
               i, (unsigned long long)v->addr, v->w, v->h, v->d, v->target, v->layers, v->fmt, (int)v->tf.vk, lv, ly, nl,
               S.pass_w, S.pass_h, S.pass_layers, g_pass_draws, S.gs ? " (geometry stage bound)" : "",
               px ? path : "not readable", (unsigned long long)(lit * 100 / n), (unsigned long long)(sum[0] / n),
               (unsigned long long)(sum[1] / n), (unsigned long long)(sum[2] / n));
    }
    cb_begin();   // (read_rgba8 ran the recorded work)
    if (!S.ncolor || (S.ncolor == 1 && !S.ct[0]))
        rt_log("vk: pass dump %llu.%u: depth only (%#llx), pass %ux%u, %u draws", (unsigned long long)frame, pass,
               S.dt ? (unsigned long long)S.dt->addr : 0ull, S.pass_w, S.pass_h, g_pass_draws);
}

static void be_finish(void) {
    plat_mutex_lock(&g_lock);
    if (g_up) cb_flush();
    rt_log("vk: %llu submissions, %llu ops, %llu draws (%llu drawn by the debug shaders, %llu skipped: %llu no target, "
           "%llu attribute, %llu primitive, %llu memory), %llu clears, %llu copies, %llu presents, %llu frames dumped, "
           "%llu images (%.1f MiB), %llu presents not shown in the window",
           (unsigned long long)st.submits, (unsigned long long)st.ops, (unsigned long long)st.draws,
           (unsigned long long)st.draws_done, (unsigned long long)st.draws_skipped, (unsigned long long)st.skip_no_rt,
           (unsigned long long)st.skip_attr, (unsigned long long)st.skip_prim, (unsigned long long)st.skip_mem,
           (unsigned long long)st.clears, (unsigned long long)st.copies, (unsigned long long)st.presents,
           (unsigned long long)st.dumps, (unsigned long long)st.images, st.image_bytes / 1048576.0,
           (unsigned long long)st.window_fail);
    if (st.draws_ind)
        rt_log("vk: %llu indirect indexed draws, %llu of them empty (no index or no instance)",
               (unsigned long long)st.draws_ind, (unsigned long long)st.draws_ind_empty);
    gs_stats_log();
    plat_mutex_unlock(&g_lock);
}

// Texel access by the CPU: the region from the image when the texture has one, else from the storage
static int texel_box(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *rows, uint64_t row, uint64_t img,
                     int to_linear) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!bpb) return -1;
    uint32_t level = v && v->set_levels ? v->base_level : 0, layer0 = v && v->set_layers ? v->min_layer : 0;
    uint32_t wb = (uint32_t)((r->width + bw - 1) / bw) * (uint32_t)bpb, hb = (uint32_t)((r->height + bh - 1) / bh);
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    for (int z = 0; z < (r->depth > 0 ? r->depth : 1); z++) {
        uint32_t layer = is3d ? layer0 : layer0 + (uint32_t)r->zoffset + (uint32_t)z, zz = is3d ? (uint32_t)(r->zoffset + z) : 0;
        if (nvn_texels_box(&t->d, level, layer, (uint32_t)(r->xoffset / bw) * (uint32_t)bpb, (uint32_t)(r->yoffset / bh), zz,
                           wb, hb, t->mem, rows + (uint64_t)z * img, row, to_linear))
            return -1;
    }
    return 0;
}

static void be_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row,
                           uint64_t img) {
    plat_mutex_lock(&g_lock);
    device_up();
    VTex **s = tex_slot((uintptr_t)t->mem, &t->d);
    VTex *x = *s && (*s)->img ? *s : NULL;
    Sub sb;
    if (x && sub_of(x, v, v != NULL, r, &sb) && !x->tf.astc_bw && !x->tf.expand_rgb && !(x->tf.depth && x->tf.stencil)) {
        int bw, bh, bpb = nvn_fmt_bpb(x->fmt, &bw, &bh);
        uint64_t rb = (uint64_t)((sb.w + bw - 1) / bw) * bpb, rows = (sb.h + bh - 1) / bh;
        cb_begin();
        barrier();
        VkBuffer buf;
        uint64_t off;
        uint8_t *p = stage_try(rb * rows * sb.d * sb.nlayers, 16, &buf, &off);
        if (!p) {   // (no memory: the caller's buffer keeps what it held)
            cb_flush();
            plat_mutex_unlock(&g_lock);
            return;
        }
        VkBufferImageCopy bic = {off, 0, 0, {copy_aspect(x), sb.level, sb.layer, sb.nlayers}, {sb.x, sb.y, sb.z}, {sb.w, sb.h, sb.d}};
        vkCmdCopyImageToBuffer(g_cb, x->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &bic);
        for (uint64_t z = 0; z < sb.d * sb.nlayers; z++)
            readback_add((Readback){dst + z * img, p + z * rb * rows, rows, rb, row, rb, x->tf.d24});
        cb_flush();
    } else if (texel_box(t, v, r, dst, row, img, 1)) {
        int h = r->height > 0 ? r->height : 1, d = r->depth > 0 ? r->depth : 1;
        for (int z = 0; z < d; z++) memset(dst + (uint64_t)z * img, 0, row * (uint64_t)h);
    }
    plat_mutex_unlock(&g_lock);
}

static void be_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row,
                            uint64_t img) {
    plat_mutex_lock(&g_lock);
    device_up();
    if (!nvn_gpu_only((uintptr_t)t->mem)) texel_box(t, v, r, (uint8_t *)src, row, img, 0);   // the storage first
    VTex **s = tex_slot((uintptr_t)t->mem, &t->d);
    VTex *x = *s && (*s)->img ? *s : NULL;
    Sub sb;
    if (x && sub_of(x, v, v != NULL, r, &sb) && !x->tf.astc_bw && !x->tf.expand_rgb && !(x->tf.depth && x->tf.stencil)) {
        int bw, bh, bpb = nvn_fmt_bpb(x->fmt, &bw, &bh);
        uint64_t rb = (uint64_t)((sb.w + bw - 1) / bw) * bpb, rows = (sb.h + bh - 1) / bh;
        cb_begin();
        VkBuffer buf;
        uint64_t off;
        uint64_t slices = sb.d * sb.nlayers;
        uint8_t *p = stage_try(rb * rows * slices, 16, &buf, &off);
        if (!p) {   // (the storage has it: the next image made from it shows it)
            cb_flush();
            plat_mutex_unlock(&g_lock);
            return;
        }
        for (uint64_t z = 0; z < slices; z++)
            for (uint64_t y = 0; y < rows; y++) {
                memcpy(p + (z * rows + y) * rb, src + z * img + y * row, rb);
                if (x->tf.d24) d24_to_float(p + (z * rows + y) * rb, rb);
            }
        VkBufferImageCopy bic = {off, 0, 0, {copy_aspect(x), sb.level, sb.layer, sb.nlayers}, {sb.x, sb.y, sb.z}, {sb.w, sb.h, sb.d}};
        barrier();
        vkCmdCopyBufferToImage(g_cb, buf, x->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
        barrier();
        cb_flush();
    }
    plat_mutex_unlock(&g_lock);
}

static void be_guest_written(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void be_guest_read(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void be_cpu_synced(uint64_t fence) { (void)fence; }

// ---- Replay queue (gfx_async, FF_GFX_ASYNC; default on): the replay of a submission, the wait for the GPU and presents run
// on one host thread of their own, so the game's render thread records the next frame meanwhile (console, 01.16: its
// 8 ms a frame came on top of 31 ms of replay and 9 ms of GPU wait). Everything whose order against the submissions
// matters goes through the queue: texture and sampler registrations, texture releases, presents. NVN's own rules make it
// safe: a fence value is done only after its submission's results are in guest memory, and the front end clones or keeps
// what a queued submission reads (nvn_submit_prepare_async). A present returns once the present before it is done, so the
// game is at most one frame ahead. What needs the images now (texel access, finish) waits for the queue first.
enum { RQ_SUBMIT, RQ_PRESENT, RQ_TEX, RQ_SAMP, RQ_REL };
typedef struct {
    int kind, n, id, has;
    uint64_t no, fence;
    union {
        struct { tex_t t; view_t v; int crop[4]; uint64_t at; } x;
        samp_par samp;
        uint64_t h[24];   // a submission's handles; more: malloc'd, h[0] the pointer
    } u;
} RqItem;
#define RQ_CAP 1024u
static RqItem *rq_v;
static uint64_t rq_head, rq_tail;            // taken from / added at; rq_lock
static uint64_t rq_done, rq_pres_in, rq_pres_done;   // items finished; presents queued and finished
static uint64_t rq_replayed;                 // gfx_replayed_submits
static PlatMutex rq_lock = PLAT_MUTEX_INIT;
static PlatCond rq_more, rq_step;            // an item was added; an item was finished
static int rq_state;                         // 0 undecided, 1 on, -1 off

// ---- Reading ahead. The game makes a shader program right before its first draw, a frame ahead at most, and its pipeline
// takes the PS4 150 to 250 ms. After a program was made (and for a few presents more) the submissions in the queue are
// read before they are replayed, by the replay thread: only their state, and for the draws and dispatches with a new
// program the pipeline they will ask for. Those that do not exist go to the builder threads at once: several are made
// side by side, and the replay thread finds them begun or done.
#define SCAN_PRESENTS 4u
static struct {
    uint32_t sets;                 // g_prog_sets at the last look
    uint64_t old, last, until;     // programs up to serial `old` are not new; g_prog_last while idle; the present to stop at
    uint64_t next;                 // the queue position s belongs to
    uint8_t fresh[3], dirty;       // the bound vertex, fragment and compute programs are new; state changed since the last draw
    const uint8_t *miss[3];        // code that has no shader (yet)
    uint64_t miss_ah[3];
    struct { uint32_t id; uint8_t type, fmt; } tex[256];   // registrations still in the queue
    int ntex;
    __typeof__(S) s, keep;
} scan;

static int scan_fresh(uint64_t serial) {
    static struct { uint64_t serial, at; } met[4096];
    if (serial <= scan.old) return 0;
    uint64_t i = serial % 4096;
    if (met[i].serial != serial) met[i].serial = serial, met[i].at = st.presents;
    return st.presents - met[i].at < SCAN_PRESENTS;
}

static const GfxShader *scan_shader(int k) {   // stage_shader for a draw still to come
    static const int nvn_st[3] = {NVN_SHADER_STAGE_VERTEX, NVN_SHADER_STAGE_FRAGMENT, NVN_SHADER_STAGE_COMPUTE};
    static const int gfx_st[3] = {GFX_STAGE_VS, GFX_STAGE_FS, GFX_STAGE_CS};
    const p_prog_stage *ps = &S.sh[k];
    if (!ps->ctl || !ps->code || !ps->len || !guest_src((uintptr_t)ps->ctl, 0x880) || !guest_src((uintptr_t)ps->code, ps->len))
        return NULL;
    AnswersMemo *w = answers_memo(k, nvn_st[k], ps->ctl);
    GfxShaderAnswers a = w->a;
    int own = 0;   // a handle not registered yet: what its queued registration says, else a 2D texture
    for (int i = 0; i < 32; i++) {
        uint32_t id = S.tex[nvn_st[k]][i] & 0xfffff;
        if (!S.tex[nvn_st[k]][i]) continue;
        for (int j = scan.ntex; j--;)
            if (scan.tex[j].id == id) { own |= a.tex_type[i] != scan.tex[j].type, a.tex_type[i] = scan.tex[j].type; break; }
        if (!a.tex_type[i]) a.tex_type[i] = GFX_TEX_2D, own = 1;
    }
    for (int i = 0; i < 16 && scan.ntex; i++) {
        uint32_t id = S.img[nvn_st[k]][i] & 0xfffff;
        for (int j = scan.ntex; j-- && S.img[nvn_st[k]][i];)
            if (scan.tex[j].id == id) { a.img_type[i] = scan.tex[j].type, a.img_format[i] = scan.tex[j].fmt, own = 1; break; }
    }
    uint64_t ah = own ? hash64(&a, sizeof a) ^ (uint64_t)k : w->ah;
    Memo *set = g_memo[(hash64(&ps->ctl, sizeof ps->ctl) ^ ah) % 1024];   // (as stage_shader)
    for (int i = 0; i < 4; i++)
        if (set[i].ctl == ps->ctl && set[i].ah == ah && set[i].code == ps->code && set[i].len == ps->len) return set[i].s;
    if (scan.miss[k] == ps->code && scan.miss_ah[k] == ah) return NULL;
    const GfxShader *s = gfx_shader_peek(gfx_st[k], ps->ctl, ps->code, ps->len, &a);
    if (s) memmove(set + 1, set, 3 * sizeof *set), *set = (Memo){ps->ctl, ps->code, ps->len, ah, s};
    else scan.miss[k] = ps->code, scan.miss_ah[k] = ah;
    return s;
}

// The format a render target will have (begin_rendering); no image is made
static VTex *scan_target(const tex_t *t, int depth, TexVkFormat *tf) {
    memset(tf, 0, sizeof *tf);
    if (!t) return NULL;
    VTex *v = *tex_slot((uintptr_t)t->mem, &t->d);
    if (v) {
        if (v->img && (depth ? v->ds_rt : v->color_rt)) *tf = v->tf;
        return v;
    }
    TexVkFormat f;
    if (!tex_vk_format(t->d.format, &f)) return NULL;
    VkFormatFeatureFlags ff = vk_format_props(f.vk).optimalTilingFeatures;
    if (depth ? (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0
              : (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !f.depth && !f.stencil) *tf = f;
    return NULL;
}

static void scan_want(PipeBuild *b, int how) {
    int s = b ? __atomic_load_n(&b->state, __ATOMIC_ACQUIRE) : PB_READY;
    if (s != PB_PREPARING && s != PB_QUEUED) return;
    if (s == PB_PREPARING) pb.scan_found++;
    pipe_want(b, how);
}

static void scan_draw(int prim) {
    VkPrimitiveTopology topo;
    int cls;
    scan.dirty = 0;
    if (!S.has_rt || S.gs || S.render_off || !S.sh[0].ctl || !topology(prim, &topo, &cls)) return;
    TexVkFormat tf;
    S.ncolor = S.rt.n > 8 ? 8 : S.rt.n, S.samples = 1, S.dfmt = VK_FORMAT_UNDEFINED;
    int any = 0;
    for (int i = 0; i < S.ncolor; i++) {
        scan_target(S.rt.color[i], 0, &tf);
        if ((S.cfmt[i] = tf.vk) == VK_FORMAT_UNDEFINED) continue;
        S.samples = S.rt.color[i]->d.samples > 1 ? S.rt.color[i]->d.samples : 1;
        any = 1;
    }
    scan_target(S.rt.depth, 1, &tf);
    if ((S.dfmt = tf.vk) != VK_FORMAT_UNDEFINED && !any) S.samples = S.rt.depth->d.samples > 1 ? S.rt.depth->d.samples : 1;
    if (!any && S.dfmt == VK_FORMAT_UNDEFINED) return;
    const GfxShader *vs = scan_shader(0), *fs = vs && S.sh[1].ctl ? scan_shader(1) : NULL;
    if (!vs || (S.sh[1].ctl && !fs)) return;
    GKey k;
    key_form(&k, vs, fs, cls, tf.depth, tf.stencil);
    GPipe *gp = gpipe_entry(&k, gkey_hash(&k), 0, 0);
    scan_want(gp ? &gp->b : NULL, pb.skip == SKIP_ANY || (pb.skip == SKIP_EFFECTS && key_is_effect(&k)) ? PIPE_SOON : PIPE_MUST);
}

static void scan_walk(uint64_t handle, int depth) {
    if (depth > 8) return;
    for (const op_hdr *h = nvn_op_first(handle);; h = nvn_op_next(h)) {
        const void *a = nvn_op_payload(h);
        switch (h->op) {
        case OP_END: return;
        case OP_CALL: scan_walk(((const p_jump *)a)->target, depth + 1); break;
        case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND:   // (the primitive comes first in all three)
            if (scan.dirty && (scan.fresh[0] || scan.fresh[1])) scan_draw(*(const int32_t *)a);
            break;
        case OP_DISPATCH: case OP_DISPATCH_IND:
            if (scan.fresh[2] && !S.render_off) {
                const GfxShader *cs = scan_shader(2);
                CPipe *c = cs ? cpipe_entry(cs, 0, 0) : NULL;
                scan_want(c ? &c->b : NULL, PIPE_MUST);
            }
            break;
        case OP_SET_RT: case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_BIND_VATTR: case OP_BIND_VSTREAM:
        case OP_BIND_TEX: case OP_BIND_IMG: case OP_DEPTH_CLAMP: case OP_RENDER_ENABLE:
            scan.dirty = 1;
            state_op(h->op, a);
            if (h->op == OP_BIND_PROGRAM) {
                const p_bind_program *b = a;
                int fresh = scan_fresh(b->serial);
                for (int k = 0; k < 3; k++) if (b->stages & prog_bits[k]) scan.fresh[k] = (uint8_t)fresh;
            }
            break;
        default: break;
        }
    }
}

static void scan_state(const void *s) {   // S is now another moment's: what is remembered of its handles by c2_revision is not
    memcpy(&S, s, sizeof S);
    for (int i = 0; i < 6; i++) c2_revision[i]++;
    g_key_rev++;   // (nor the last draw's pipeline key)
}
static void scan_ahead(uint64_t head, uint64_t tail) {   // the queue from head on, before head is replayed
    if (!g_up || !pb.scan || !S.state_init) return;
    uint64_t newest = __atomic_load_n(&g_prog_last, __ATOMIC_SEQ_CST);
    uint32_t sets = __atomic_load_n(&g_prog_sets, __ATOMIC_SEQ_CST);
    if (sets != scan.sets) {
        if (st.presents >= scan.until) scan.old = scan.last;
        scan.sets = sets, scan.until = st.presents + SCAN_PRESENTS;
    }
    if (st.presents >= scan.until || dg_rec) {
        scan.last = newest, scan.next = 0;
        return;
    }
    uint64_t at = scan.next > head ? scan.next : head;
    if (at >= tail) return;
    uint64_t start = plat_now_ns();
    plat_mutex_lock(&g_lock);
    memcpy(&scan.keep, &S, sizeof S);
    if (scan.next > head) scan_state(&scan.s);
    else memset(scan.fresh, 0, sizeof scan.fresh), scan.ntex = 0;
    for (; at < tail; at++) {
        const RqItem *it = &rq_v[at % RQ_CAP];
        if (it->kind == RQ_TEX && it->id >= 0) {
            int i = scan.ntex < (int)(sizeof scan.tex / sizeof *scan.tex) ? scan.ntex++ : (int)(at % (sizeof scan.tex / sizeof *scan.tex));
            scan.tex[i].id = (uint32_t)it->id, scan.tex[i].type = tex_answer_of(&it->u.x.t, it->has ? &it->u.x.v : NULL);
            scan.tex[i].fmt = img_format_of(&it->u.x.t);
        } else if (it->kind == RQ_SUBMIT) {
            const uint64_t *h = it->n <= 24 ? it->u.h : (const uint64_t *)(uintptr_t)it->u.h[0];
            for (int i = 0; i < it->n; i++) scan_walk(h[i], 0);
            pb.scanned++;
        }
    }
    memcpy(&scan.s, &S, sizeof S);
    scan_state(&scan.keep);
    scan.next = at;
    plat_mutex_unlock(&g_lock);
    pb.scan_ns += plat_now_ns() - start;
}

// A guest page fault found no memory and waits: frees some now, not only at the next present, which may need that thread.
static void rq_low_memory(void) {
    if (plat_direct_low() == g_low_seen || !g_up) return;
    plat_mutex_lock(&g_lock);
    tex_trim();
    plat_mutex_unlock(&g_lock);
}

static void rq_thread(void *arg) {
    (void)arg;
    plat_thread_name("nvn-replay");
    plat_fault_nowait();
    for (;;) {
        rq_low_memory();
        plat_mutex_lock(&rq_lock);
        while (rq_head == rq_tail) {
            plat_cond_wait_until(&rq_more, &rq_lock, plat_now_ns() + 20000000ull);
            if (rq_head != rq_tail || plat_direct_low() == g_low_seen) continue;
            plat_mutex_unlock(&rq_lock);
            rq_low_memory();
            plat_mutex_lock(&rq_lock);
        }
        RqItem *it = &rq_v[rq_head % RQ_CAP];   // (its slot is free only once rq_head moves past it)
        uint64_t head = rq_head, tail = rq_tail;
        plat_mutex_unlock(&rq_lock);
        scan_ahead(head, tail);
        switch (it->kind) {
        case RQ_SUBMIT: {
            uint64_t *h = it->n <= 24 ? it->u.h : (uint64_t *)(uintptr_t)it->u.h[0];
            submit_run(h, it->n, it->fence);
            if (h != it->u.h) free(h);
            __atomic_store_n(&rq_replayed, it->no, __ATOMIC_RELEASE);
            break;
        }
        case RQ_PRESENT: be_present(&it->u.x.t, it->has ? it->u.x.crop : NULL, it->u.x.at); break;
        case RQ_TEX: be_texture_register(it->id, &it->u.x.t, it->has ? &it->u.x.v : NULL); break;
        case RQ_SAMP: be_sampler_register(it->id, &it->u.samp); break;
        case RQ_REL: be_texture_release(&it->u.x.t); break;
        }
        plat_mutex_lock(&rq_lock);
        if (it->kind == RQ_PRESENT) rq_pres_done++;
        rq_head++;
        rq_done++;
        plat_cond_broadcast(&rq_step);
        plat_mutex_unlock(&rq_lock);
    }
}

int gfx_replay_async(void) {
    int st0 = __atomic_load_n(&rq_state, __ATOMIC_ACQUIRE);
    if (st0) return st0 > 0;
    plat_mutex_lock(&rq_lock);
    if (!rq_state) {
        int on = gfx_backend() == &gfx_vulkan_backend && ff_cfg_on("gfx_async", 1);
        if (on) {
            rq_v = calloc(RQ_CAP, sizeof *rq_v);
            plat_cond_init(&rq_more), plat_cond_init(&rq_step);
            on = rq_v && plat_thread_start(rq_thread, NULL, "nvn-replay", 256u << 20)   // (as the guest threads' stacks: backed on use)
                       != NULL;
        }
        rt_log("vk: replay on %s", on ? "its own thread (FF_GFX_ASYNC=0: the submitting thread)" : "the submitting thread");
        __atomic_store_n(&rq_state, on ? 1 : -1, __ATOMIC_RELEASE);
    }
    st0 = rq_state;
    plat_mutex_unlock(&rq_lock);
    return st0 > 0;
}
uint64_t gfx_replayed_submits(void) {
    return gfx_replay_async() ? __atomic_load_n(&rq_replayed, __ATOMIC_ACQUIRE) : nvn_submit_count();
}

// The next free slot, with rq_lock held (waits while the queue is full); rq_push hands it over and unlocks.
static RqItem *rq_slot(int kind) {
    plat_mutex_lock(&rq_lock);
    while (rq_tail - rq_head >= RQ_CAP) plat_cond_wait(&rq_step, &rq_lock);
    RqItem *it = &rq_v[rq_tail % RQ_CAP];
    it->kind = kind;
    return it;
}
static void rq_push(void) {
    rq_tail++;
    plat_cond_signal(&rq_more);
    plat_mutex_unlock(&rq_lock);
}
static void rq_drain(void) {   // everything queued before the call is done (never from the replay thread)
    if (__atomic_load_n(&rq_state, __ATOMIC_ACQUIRE) <= 0) return;
    plat_mutex_lock(&rq_lock);
    for (uint64_t want = rq_tail; rq_done < want;) plat_cond_wait(&rq_step, &rq_lock);
    plat_mutex_unlock(&rq_lock);
}
static int rq_wait_fence(uint64_t value, uint64_t timeout_ns) {
    if (value <= __atomic_load_n(&g_fence_value, __ATOMIC_ACQUIRE)) return 1;
    if (!timeout_ns || __atomic_load_n(&rq_state, __ATOMIC_ACQUIRE) <= 0) return 0;
    uint64_t now = plat_now_ns(), end = timeout_ns > ~0ull - now ? ~0ull : now + timeout_ns;
    plat_mutex_lock(&rq_lock);
    int ok;
    while (!(ok = value <= __atomic_load_n(&g_fence_value, __ATOMIC_ACQUIRE))) {
        if (end == ~0ull) plat_cond_wait(&rq_step, &rq_lock);
        else if (plat_now_ns() >= end) break;
        else plat_cond_wait_until(&rq_step, &rq_lock, end);
    }
    plat_mutex_unlock(&rq_lock);
    return ok;
}

// The back end's entries
static uint64_t ent_submit(const uint64_t *handles, int n) {
    if (!gfx_replay_async()) return be_submit(handles, n);
    perf_note_submit_thread();
    uint64_t *big = NULL;
    if (n > 24 && !(big = malloc(sizeof *big * (size_t)n))) rt_fatal("vk: out of memory (submit of %d handles)", n);
    RqItem *it = rq_slot(RQ_SUBMIT);
    it->n = n;
    if (n) memcpy(big ? big : it->u.h, handles, sizeof *handles * (size_t)n);
    if (big) it->u.h[0] = (uint64_t)(uintptr_t)big;
    it->no = nvn_submit_count();   // (the front end counts and queues a submission under one lock)
    uint64_t v = it->fence = __atomic_add_fetch(&g_fence_issued, 1, __ATOMIC_ACQ_REL);
    rq_push();
    return v;
}
static void ent_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    if (!t || !gfx_replay_async()) {
        rq_drain();
        be_present(t, crop, at_ns);
        return;
    }
    perf_note_present_thread();
    RqItem *it = rq_slot(RQ_PRESENT);
    it->u.x.t = *t;
    it->has = crop != NULL;
    if (crop) memcpy(it->u.x.crop, crop, sizeof it->u.x.crop);
    it->u.x.at = at_ns;
    uint64_t mine = ++rq_pres_in;
    rq_push();
    plat_mutex_lock(&rq_lock);
    while (rq_pres_done + 1 < mine) plat_cond_wait(&rq_step, &rq_lock);
    plat_mutex_unlock(&rq_lock);
}
static void ent_texture_register(int id, const tex_t *t, const view_t *v) {
    if (!t || !gfx_replay_async()) { be_texture_register(id, t, v); return; }
    RqItem *it = rq_slot(RQ_TEX);
    it->id = id, it->u.x.t = *t, it->has = v != NULL;
    if (v) it->u.x.v = *v;
    rq_push();
}
static void ent_sampler_register(int id, const samp_par *p) {
    if (!p || !gfx_replay_async()) { be_sampler_register(id, p); return; }
    RqItem *it = rq_slot(RQ_SAMP);
    it->id = id, it->u.samp = *p;
    rq_push();
}
static void ent_texture_release(const tex_t *t) {
    if (!t || !gfx_replay_async()) { be_texture_release(t); return; }
    RqItem *it = rq_slot(RQ_REL);
    it->u.x.t = *t;
    rq_push();
}
static int ent_pool_init(pool_t *p) {
    if (g_up && !dx.placed && !dx.import) return 1;   // (nothing to do there; no wait for a replay's lock)
    return be_pool_init(p);
}
static void ent_pool_fini(pool_t *p) {
    if (!g_npl) return;
    rq_drain();
    be_pool_fini(p);
}
static void ent_finish(void) { rq_drain(), be_finish(); }
static void ent_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    rq_drain();
    be_read_texels(t, v, r, dst, row, img);
}
static void ent_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row, uint64_t img) {
    rq_drain();
    be_write_texels(t, v, r, src, row, img);
}

const GfxBackend gfx_vulkan_backend = {
    .name = "vulkan",
    .pool_init = ent_pool_init,
    .pool_fini = ent_pool_fini,
    .pool_map_virtual = be_pool_map_virtual,
    .texture_register = ent_texture_register,
    .sampler_register = ent_sampler_register,
    .texture_release = ent_texture_release,
    .program_release = be_program_release,
    .program_set = be_program_set,
    .submit = ent_submit,
    .fence_wait = be_fence_wait,
    .fence_done = be_fence_done,
    .present = ent_present,
    .finish = ent_finish,
    .read_texels = ent_read_texels,
    .write_texels = ent_write_texels,
    .guest_written = be_guest_written,
    .guest_read = be_guest_read,
    .cpu_synced = be_cpu_synced,
};

// ---------------------------------------------------------------- vertex formats
// TotK Recomp vk_pipeline.c vtx_formats / widen / vk_vertex_format (after LAS Recomp exec.c and MacNativeGames vfmt, MIT)
typedef struct { VkFormat vk; uint8_t type; } VtxFmt;
#define F(v) {VK_FORMAT_##v, GFX_TYPE_FLOAT}
#define U(v) {VK_FORMAT_##v, GFX_TYPE_UINT}
#define I(v) {VK_FORMAT_##v, GFX_TYPE_SINT}
static const VtxFmt vtx_formats[0x9B] = {
    [0x01] = F(R8_UNORM), [0x02] = F(R8_SNORM), [0x03] = U(R8_UINT), [0x04] = I(R8_SINT), [0x05] = F(R16_SFLOAT),
    [0x06] = F(R16_UNORM), [0x07] = F(R16_SNORM), [0x08] = U(R16_UINT), [0x09] = I(R16_SINT), [0x0A] = F(R32_SFLOAT),
    [0x0B] = U(R32_UINT), [0x0C] = I(R32_SINT), [0x0D] = F(R8G8_UNORM), [0x0E] = F(R8G8_SNORM), [0x0F] = U(R8G8_UINT),
    [0x10] = I(R8G8_SINT), [0x11] = F(R16G16_SFLOAT), [0x12] = F(R16G16_UNORM), [0x13] = F(R16G16_SNORM),
    [0x14] = U(R16G16_UINT), [0x15] = I(R16G16_SINT), [0x16] = F(R32G32_SFLOAT), [0x17] = U(R32G32_UINT),
    [0x18] = I(R32G32_SINT), [0x19] = F(R8G8B8_UNORM), [0x1A] = F(R8G8B8_SNORM), [0x1B] = U(R8G8B8_UINT),
    [0x1C] = I(R8G8B8_SINT), [0x1D] = F(R16G16B16_SFLOAT), [0x1E] = F(R16G16B16_UNORM), [0x1F] = F(R16G16B16_SNORM),
    [0x20] = U(R16G16B16_UINT), [0x21] = I(R16G16B16_SINT), [0x22] = F(R32G32B32_SFLOAT), [0x23] = U(R32G32B32_UINT),
    [0x24] = I(R32G32B32_SINT), [0x25] = F(R8G8B8A8_UNORM), [0x26] = F(R8G8B8A8_SNORM), [0x27] = U(R8G8B8A8_UINT),
    [0x28] = I(R8G8B8A8_SINT), [0x29] = F(R16G16B16A16_SFLOAT), [0x2A] = F(R16G16B16A16_UNORM),
    [0x2B] = F(R16G16B16A16_SNORM), [0x2C] = U(R16G16B16A16_UINT), [0x2D] = I(R16G16B16A16_SINT),
    [0x2E] = F(R32G32B32A32_SFLOAT), [0x2F] = U(R32G32B32A32_UINT), [0x30] = I(R32G32B32A32_SINT),
    [0x3D] = F(A2B10G10R10_UNORM_PACK32), [0x3E] = U(A2B10G10R10_UINT_PACK32), [0x3F] = F(B10G11R11_UFLOAT_PACK32),
    [0x51] = F(R8_USCALED), [0x52] = F(R8_SSCALED), [0x53] = F(R16_USCALED), [0x54] = F(R16_SSCALED),
    [0x57] = F(R8G8_USCALED), [0x58] = F(R8G8_SSCALED), [0x59] = F(R16G16_USCALED), [0x5A] = F(R16G16_SSCALED),
    [0x5D] = F(R8G8B8_USCALED), [0x5E] = F(R8G8B8_SSCALED), [0x5F] = F(R16G16B16_USCALED), [0x60] = F(R16G16B16_SSCALED),
    [0x63] = F(R8G8B8A8_USCALED), [0x64] = F(R8G8B8A8_SSCALED), [0x65] = F(R16G16B16A16_USCALED),
    [0x66] = F(R16G16B16A16_SSCALED),
    [0x55] = U(R32_UINT), [0x56] = I(R32_SINT), [0x5B] = U(R32G32_UINT), [0x5C] = I(R32G32_SINT),
    [0x61] = U(R32G32B32_UINT), [0x62] = I(R32G32B32_SINT), [0x67] = U(R32G32B32A32_UINT), [0x68] = I(R32G32B32A32_SINT),
    [0x69] = F(A2B10G10R10_SNORM_PACK32), [0x6A] = I(A2B10G10R10_SINT_PACK32), [0x6B] = F(A2B10G10R10_USCALED_PACK32),
    [0x6C] = F(A2B10G10R10_SSCALED_PACK32), [0x9A] = F(B8G8R8A8_UNORM),
};
#undef F
#undef U
#undef I

// 3-component 8/16-bit formats are not vertex formats on every GPU: read 4 components (LAS vertex_format_supported).
static VkFormat widen(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R8G8B8_USCALED: return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8_SSCALED: return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R16G16B16_USCALED: return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16_SSCALED: return VK_FORMAT_R16G16B16A16_SSCALED;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static VkFormat vk_vertex_format(int nvn_format, int *type) {
    if (type) *type = GFX_TYPE_FLOAT;
    if (nvn_format <= 0 || nvn_format >= (int)(sizeof vtx_formats / sizeof *vtx_formats)) return VK_FORMAT_UNDEFINED;
    const VtxFmt *v = &vtx_formats[nvn_format];
    if (v->vk == VK_FORMAT_UNDEFINED) return VK_FORMAT_UNDEFINED;
    if (type) *type = v->type;
    // FF (replay speed): the answer per NVN format, worked out once (asked for every attribute of every draw)
    static VkFormat memo[sizeof vtx_formats / sizeof *vtx_formats];
    static uint8_t known[sizeof vtx_formats / sizeof *vtx_formats];
    if (__atomic_load_n(&known[nvn_format], __ATOMIC_ACQUIRE)) return memo[nvn_format];
    VkFormat f = v->vk;
    VkFormatProperties fp = vk_format_props(f);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
        VkFormat w = widen(f);
        if (w != VK_FORMAT_UNDEFINED) fp = vk_format_props(w);
        if (w == VK_FORMAT_UNDEFINED || !(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            LOG_ONCE("vk: vertex format %d (NVN %#x) unsupported", (int)f, nvn_format);
            f = VK_FORMAT_UNDEFINED;
        } else {
            f = w;
        }
    }
    memo[nvn_format] = f;
    __atomic_store_n(&known[nvn_format], 1, __ATOMIC_RELEASE);
    return f;
}

// The debug path's question: the attribute's format and whether it reads as float.
static VkFormat vertex_format(int f, int *is_float) {
    int type;
    VkFormat v = vk_vertex_format(f, &type);
    *is_float = v != VK_FORMAT_UNDEFINED && type == GFX_TYPE_FLOAT;
    return v;
}

#include "../diag/vk_diag.inc"   // diag: the hooks above (frame capture, GPU pass timing, draw inspector, replay)
