// gfx_platform.h on the PS4: ps4-kit's RADV (Mesa 26, GFX7), statically linked, and its WSI on VideoOut; guest memory
// is direct memory. Built only by the PS4 build script (it globs gfx/platform/*_ps4.c); the eboot links
// ps4_kit_link_mesa (RADV, ps4_vk_wsi.cpp, SceVideoOut). The path the code follows is the one homebrew/ps4/vkprobe
// measured on the console (docs/live-runtime-plan.md "PS4 Vulkan probe results"):
//   - vkGetInstanceProcAddr comes from ps4kit_vk_get_instance_proc_addr(): RADV with the kit's surface and swapchain
//     added (no loader, no dlopen).
//   - The instance enables VK_KHR_surface + VK_EXT_headless_surface, the device VK_KHR_swapchain; the window is a
//     headless surface with a 1920x1080 B8G8R8A8_UNORM FIFO swapchain of 3 images (VideoOut flips at vsync).
//   - vk_require_astc=true in the environment before the instance: RADV then reports textureCompressionASTC_LDR and
//     decodes ASTC itself (the probe's second instance).
//   - Placed maps: RADV maps the allocation's direct memory MAP_FIXED at the address (mesa patches 0030/0031). The probe
//     mapped over a range it had reserved; vk_backend.c maps over the runtime's guest pages (16 KiB direct memory
//     pages of platform_ps4.c), which MAP_FIXED replaces. Unverified on the console: see the report / risks.
//   - Each present is composed by overlay.h (the upscaler: bilinear blit, nearest or FSR 1; the quick menu and the
//     frame counter on top; the frame rate cap before the acquire); FF_GFX_OVERLAY=0 keeps the plain blit. The
//     setting vsync=off asks for an IMMEDIATE swapchain (the kit flips at hsync: tearing) at the next start. VideoOut's
//     swapchain is always 1920x1080 (the kit's surface reports no other size), so there is no output resolution choice.
#if defined(__PS4__) || defined(__ORBIS__)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "../gfx_platform.h"
#include "../host.h"
#include "../overlay.h"
#include "../framegen/framegen.h"
#include "settings.h"

// ps4-kit gpu/ps4_vk_wsi.cpp, C entry points (the header is C++)
void *ps4kit_vk_get_instance_proc_addr(void);
void ps4kit_set_log(void (*log)(const char *line));
// libkernel
int sceKernelAllocateDirectMemory(off_t start, off_t end, size_t len, size_t align, int type, off_t *phys);
int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, off_t phys, size_t align);
size_t sceKernelGetDirectMemorySize(void);
int setenv(const char *name, const char *value, int overwrite);

enum { K_PROT_RW = 3, K_MAP_FIXED = 0x10, K_WB_ONION = 0 };
#define UNIT 0x4000ull   // platform_ps4.c's page; RADV's minPlacedMemoryMapAlignment

PFN_vkGetInstanceProcAddr gfxp_vk_loader(void) { return (PFN_vkGetInstanceProcAddr)ps4kit_vk_get_instance_proc_addr(); }

static void kit_log(const char *line) { rt_log("ps4kit: %s", line); }

void gfxp_before_instance(void) {
    ps4kit_set_log(kit_log);   // the WSI's messages (swapchain, flips) into the runtime's log
    const char *e = plat_getenv("FF_GFX_ASTC");
    if (!(e && !strcmp(e, "0"))) setenv("vk_require_astc", "true", 0);
    // RADV's pipeline cache (MESA_SHADER_CACHE_DIR is read with getenv on the PS4, kit patch 0025)
    if (!plat_getenv("MESA_SHADER_CACHE_DIR")) {
        plat_mkdir_p("/data/FFRL00001/mesa-cache");
        setenv("MESA_SHADER_CACHE_DIR", "/data/FFRL00001/mesa-cache", 0);
    }
    // In front of it, read only, the pipelines the package carries, compiled on the PC by this very driver
    // (tools/driver_pc/make_driver_cache.sh). FF_DRIVER_CACHE=0: without.
    e = plat_getenv("FF_DRIVER_CACHE");
    if (!(e && !strcmp(e, "0")) && plat_exists("/app0/driver-cache.foz") == 1) {
        setenv("MESA_DISK_CACHE_COMBINE_RW_WITH_RO_FOZ", "1", 0);
        // (-more: guesses, read from the file when one is asked for)
        setenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS", plat_exists("/app0/driver-cache-more.foz") == 1 ?
               "/app0/driver-cache,/app0/driver-cache-more" : "/app0/driver-cache", 0);
    }
}

static int window_wanted(void) {
    const char *e = plat_getenv("FF_GFX_WINDOW");
    return !(e && !strcmp(e, "0"));
}

uint32_t gfxp_instance_extensions(const char **names, uint32_t max) {
    if (!window_wanted() || max < 2) return 0;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
    return 2;
}

uint32_t gfxp_device_extensions(const char **names, uint32_t max) {
    if (!window_wanted() || max < 1) return 0;
    names[0] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    return 1;
}

// ---- guest memory
uint64_t gfxp_place_unit(void) { return UNIT; }

int gfxp_guest_back(uint64_t a, uint64_t n) {
    // Direct memory of our own (WB onion: cached, as the runtime's guest memory). Without the runtime's
    // mem_guest_unbind (RT_HAVE_MEM_GUEST_REBIND) it is never given back: the runtime does not know of it.
    off_t phys = 0;
    int r = sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), (size_t)n, UNIT, K_WB_ONION, &phys);
    if (r) {
        rt_log("gfx/ps4: sceKernelAllocateDirectMemory(%#llx) = %#x", (unsigned long long)n, (unsigned)r);
        return 0;
    }
    void *p = (void *)(uintptr_t)a;
    r = sceKernelMapDirectMemory(&p, (size_t)n, K_PROT_RW, K_MAP_FIXED, phys, UNIT);
    if (r || p != (void *)(uintptr_t)a) {
        rt_log("gfx/ps4: sceKernelMapDirectMemory(%#llx, %#llx, fixed) = %#x -> %p", (unsigned long long)a,
               (unsigned long long)n, (unsigned)r, p);
        return 0;
    }
    memset(p, 0, (size_t)n);
    return 1;
}

// ---- window: a headless surface and a FIFO swapchain on VideoOut (ps4-kit WSI)
#define NFRAMES 2
static struct {
    int up, failed;
    VkDevice dev;
    VkQueue queue;
    VkSurfaceKHR surface;
    VkSwapchainKHR sc;
    VkFormat fmt;
    VkExtent2D ext;
    VkImage img[8];
    uint32_t nimg, frame;
    VkCommandPool pool;
    VkCommandBuffer cb[NFRAMES];
    VkFence fence[NFRAMES];
    VkSemaphore acquired[NFRAMES];
    uint64_t presents;
    int vsync, overlay;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkQueuePresentKHR present;
    PFN_vkWaitForFences wait;
    PFN_vkResetFences reset;
    PFN_vkResetCommandBuffer reset_cb;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkEndCommandBuffer end;
    PFN_vkCmdPipelineBarrier barrier;
    PFN_vkCmdBlitImage blit;
    PFN_vkQueueSubmit submit;
} W;

#define WCHECK(what, x)                                                                                                \
    do {                                                                                                               \
        VkResult r_ = (x);                                                                                             \
        if (r_ != VK_SUCCESS) {                                                                                        \
            rt_log("gfx/ps4: window: %s failed (%d)", what, (int)r_);                                                  \
            W.failed = 1;                                                                                              \
            return 0;                                                                                                  \
        }                                                                                                              \
    } while (0)

int gfxp_window_open(const GfxpVk *vk) {
    if (W.up) return 1;
    if (W.failed || !window_wanted()) return 0;
    PFN_vkGetInstanceProcAddr gipa = vk->gipa;
#define IFN(n) PFN_##n n = (PFN_##n)gipa(vk->inst, #n)
    IFN(vkCreateHeadlessSurfaceEXT);
    IFN(vkGetPhysicalDeviceSurfaceSupportKHR);
    IFN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    IFN(vkGetPhysicalDeviceSurfaceFormatsKHR);
    IFN(vkGetDeviceProcAddr);
#undef IFN
    if (!vkCreateHeadlessSurfaceEXT || !vkGetPhysicalDeviceSurfaceFormatsKHR || !vkGetDeviceProcAddr) {
        rt_log("gfx/ps4: window: the WSI's surface entry points are missing");
        W.failed = 1;
        return 0;
    }
    PFN_vkGetDeviceProcAddr gdpa = vkGetDeviceProcAddr;
#define DFN(n) PFN_##n n = (PFN_##n)gdpa(vk->dev, #n)
    DFN(vkCreateSwapchainKHR);
    DFN(vkGetSwapchainImagesKHR);
    DFN(vkCreateCommandPool);
    DFN(vkAllocateCommandBuffers);
    DFN(vkCreateFence);
    DFN(vkCreateSemaphore);
#undef DFN
    W.acquire = (PFN_vkAcquireNextImageKHR)gdpa(vk->dev, "vkAcquireNextImageKHR");
    W.present = (PFN_vkQueuePresentKHR)gdpa(vk->dev, "vkQueuePresentKHR");
    W.wait = (PFN_vkWaitForFences)gdpa(vk->dev, "vkWaitForFences");
    W.reset = (PFN_vkResetFences)gdpa(vk->dev, "vkResetFences");
    W.reset_cb = (PFN_vkResetCommandBuffer)gdpa(vk->dev, "vkResetCommandBuffer");
    W.begin = (PFN_vkBeginCommandBuffer)gdpa(vk->dev, "vkBeginCommandBuffer");
    W.end = (PFN_vkEndCommandBuffer)gdpa(vk->dev, "vkEndCommandBuffer");
    W.barrier = (PFN_vkCmdPipelineBarrier)gdpa(vk->dev, "vkCmdPipelineBarrier");
    W.blit = (PFN_vkCmdBlitImage)gdpa(vk->dev, "vkCmdBlitImage");
    W.submit = (PFN_vkQueueSubmit)gdpa(vk->dev, "vkQueueSubmit");
    if (!vkCreateSwapchainKHR || !vkGetSwapchainImagesKHR || !W.acquire || !W.present) {
        rt_log("gfx/ps4: window: swapchain entry points are missing (VK_KHR_swapchain not enabled?)");
        W.failed = 1;
        return 0;
    }
    W.dev = vk->dev;
    W.queue = vk->queue;
    VkHeadlessSurfaceCreateInfoEXT hci = {VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    WCHECK("vkCreateHeadlessSurfaceEXT", vkCreateHeadlessSurfaceEXT(vk->inst, &hci, NULL, &W.surface));
    VkBool32 ok = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR) vkGetPhysicalDeviceSurfaceSupportKHR(vk->phys, vk->qfam, W.surface, &ok);
    VkSurfaceCapabilitiesKHR caps;
    memset(&caps, 0, sizeof caps);
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR) vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->phys, W.surface, &caps);
    uint32_t nf = 0;
    VkSurfaceFormatKHR fmts[16];
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, W.surface, &nf, NULL);
    if (nf > 16) nf = 16;
    vkGetPhysicalDeviceSurfaceFormatsKHR(vk->phys, W.surface, &nf, fmts);
    W.fmt = VK_FORMAT_B8G8R8A8_UNORM;
    int have = 0;
    for (uint32_t i = 0; i < nf; i++) have |= fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM;
    if (!have && nf) W.fmt = fmts[0].format;
    W.ext.width = caps.currentExtent.width && caps.currentExtent.width != UINT32_MAX ? caps.currentExtent.width : 1920;
    W.ext.height = caps.currentExtent.height && caps.currentExtent.height != UINT32_MAX ? caps.currentExtent.height : 1080;
    uint32_t want = 3;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
    if (want < caps.minImageCount) want = caps.minImageCount;
    VkSwapchainCreateInfoKHR sci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = W.surface;
    sci.minImageCount = want;
    sci.imageFormat = W.fmt;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = W.ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    // settings.h vsync (read once: the swapchain is made once)
    W.vsync = strcmp(settings_get("vsync", "on"), "off") != 0;
    const char *oe = plat_getenv("FF_GFX_OVERLAY");
    W.overlay = !(oe && !strcmp(oe, "0"));
    sci.presentMode = W.vsync ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    sci.clipped = VK_TRUE;
    WCHECK("vkCreateSwapchainKHR", vkCreateSwapchainKHR(vk->dev, &sci, NULL, &W.sc));
    W.nimg = 8;
    WCHECK("vkGetSwapchainImagesKHR", vkGetSwapchainImagesKHR(vk->dev, W.sc, &W.nimg, W.img));
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vk->qfam};
    WCHECK("vkCreateCommandPool", vkCreateCommandPool(vk->dev, &pci, NULL, &W.pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, W.pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, NFRAMES};
    WCHECK("vkAllocateCommandBuffers", vkAllocateCommandBuffers(vk->dev, &cai, W.cb));
    for (int i = 0; i < NFRAMES; i++) {
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        WCHECK("vkCreateFence", vkCreateFence(vk->dev, &fci, NULL, &W.fence[i]));
        VkSemaphoreCreateInfo smi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        WCHECK("vkCreateSemaphore", vkCreateSemaphore(vk->dev, &smi, NULL, &W.acquired[i]));
    }
    W.up = 1;
    rt_log("gfx/ps4: window: headless surface (present support %d), swapchain %ux%u format %d, %u images, %s%s",
           (int)ok, W.ext.width, W.ext.height, (int)W.fmt, W.nimg, W.vsync ? "FIFO" : "IMMEDIATE (vsync off)",
           W.overlay ? ", composed by overlay.c" : ", plain blit (FF_GFX_OVERLAY=0)");
    return 1;
}

// ---- frame generation (gfx/framegen/framegen.h): with the setting framegen on, each real frame is captured and, when
// a frame between it and the last one can be made, that frame is composed (overlay.h) and presented first. FIFO puts
// the two flips one vertical blank apart.
static void present_generated(VkImage src, VkFormat fmt, uint32_t w, uint32_t h, const int crop[4]) {
    uint32_t f = W.frame++ % NFRAMES;
    if (W.wait(W.dev, 1, &W.fence[f], VK_TRUE, 2000000000ull) != VK_SUCCESS) return;
    W.reset(W.dev, 1, &W.fence[f]);
    VkCommandBuffer cb = W.cb[f];
    W.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    W.begin(cb, &bi);
    OvSource os = {src, fmt, w, h, {0, 0, 0, 0}}, gs;
    if (crop) memcpy(os.crop, crop, sizeof os.crop);
    int gen = framegen_record(cb, f, &os, &gs);   // (records the capture of this frame in any case)
    uint32_t idx = 0;
    if (gen) {
        VkResult r = W.acquire(W.dev, W.sc, 2000000000ull, W.acquired[f], VK_NULL_HANDLE, &idx);
        gen = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    }
    if (gen) {
        OvTarget ot = {W.img[idx], W.fmt, W.ext.width, W.ext.height, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0};
        overlay_record(cb, f, &gs, &ot);
    }
    W.end(cb);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, gen ? 1u : 0u, gen ? &W.acquired[f] : NULL, gen ? &ws : NULL,
                       1, &cb, 0, NULL};
    if (W.submit(W.queue, 1, &si, W.fence[f]) != VK_SUCCESS || !gen) return;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &W.sc, &idx, NULL};
    VkResult r = W.present(W.queue, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) rt_log("gfx/ps4: window: vkQueuePresentKHR (generated) = %d", (int)r);
}

int gfxp_window_present(VkImage src, VkFormat fmt, uint32_t w, uint32_t h, const int crop[4]) {
    if (!W.up) return 0;
    if (fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt == VK_FORMAT_B8G8R8A8_SRGB)
        if (!W.presents) rt_log("gfx/ps4: window: an sRGB window texture is blitted to a UNORM swapchain (the image "
                                "comes out linear, too dark)");
    if (W.overlay) overlay_frame_pace(W.vsync);   // the frame rate cap (overlay.c)
    if (W.overlay && framegen_active()) present_generated(src, fmt, w, h, crop);   // frame generation (above)
    uint32_t f = W.frame++ % NFRAMES;
    VkResult r = W.wait(W.dev, 1, &W.fence[f], VK_TRUE, 2000000000ull);
    if (r != VK_SUCCESS) {
        rt_log("gfx/ps4: window: the frame before last did not finish in 2 s (%d)", (int)r);
        return 0;
    }
    uint32_t idx = 0;
    r = W.acquire(W.dev, W.sc, 2000000000ull, W.acquired[f], VK_NULL_HANDLE, &idx);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        rt_log("gfx/ps4: window: vkAcquireNextImageKHR = %d", (int)r);
        return 0;
    }
    W.reset(W.dev, 1, &W.fence[f]);
    VkCommandBuffer cb = W.cb[f];
    W.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    W.begin(cb, &bi);
    OvSource os = {src, fmt, w, h, {0, 0, 0, 0}};
    if (crop) memcpy(os.crop, crop, sizeof os.crop);
    OvTarget ot = {W.img[idx], W.fmt, W.ext.width, W.ext.height, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0};
    if (W.overlay) framegen_replace_real(&os);   // (framegen_debug=generated_only: the generated frame again)
    if (!W.overlay || !overlay_record(cb, f, &os, &ot)) {   // (overlay.c leaves the image ready to present)
        VkImageMemoryBarrier ib[2] = {
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, W.img[idx],
             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, src,
             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}}};
        W.barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, ib);
        int32_t x0 = 0, y0 = 0, x1 = (int32_t)w, y1 = (int32_t)h;
        if (crop && crop[2] > 0 && crop[3] > 0) {
            x0 = crop[0], y0 = crop[1], x1 = crop[0] + crop[2], y1 = crop[1] + crop[3];
            if (x1 > (int32_t)w) x1 = (int32_t)w;
            if (y1 > (int32_t)h) y1 = (int32_t)h;
            if (x0 < 0 || y0 < 0 || x0 >= x1 || y0 >= y1) x0 = 0, y0 = 0, x1 = (int32_t)w, y1 = (int32_t)h;
        }
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{x0, y0, 0}, {x1, y1, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)W.ext.width, (int32_t)W.ext.height, 1}}};
        W.blit(cb, src, VK_IMAGE_LAYOUT_GENERAL, W.img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        VkImageMemoryBarrier pb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, W.img[idx],
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        W.barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &pb);
    }
    W.end(cb);
    // The WSI drops binary semaphores from submits (they lose the device on the PS4); the one queue is in order.
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &W.acquired[f], &ws, 1, &cb, 0, NULL};
    r = W.submit(W.queue, 1, &si, W.fence[f]);
    if (r != VK_SUCCESS) {
        rt_log("gfx/ps4: window: vkQueueSubmit = %d", (int)r);
        return 0;
    }
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &W.sc, &idx, NULL};
    r = W.present(W.queue, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        rt_log("gfx/ps4: window: vkQueuePresentKHR = %d", (int)r);
        return 0;
    }
    if (++W.presents == 1) rt_log("gfx/ps4: window: first present (%ux%u format %d)", w, h, (int)fmt);
    return 1;
}

// ---- files: the package's shader pack (port/live/ps4/build.sh copies build/ffrs_shaders.pack into /app0), misses
// next to the log (platform_ps4.c FFRL_DATA)
const char *gfxp_default_shader_pack(void) { return "/app0/ffrs_shaders.pack"; }
const char *gfxp_default_miss_dir(void) { return "/data/FFRL00001/shader-miss"; }
#endif
