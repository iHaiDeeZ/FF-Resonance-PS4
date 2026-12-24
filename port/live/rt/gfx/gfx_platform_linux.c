// gfx_platform.h on Linux: libvulkan.so.1 (mesa lavapipe in WSL), no window (vk_backend.c writes presented frames as
// PNG files), guest backing with mmap. The PS4's is platform/gfx_platform_ps4.c. Compiled on every platform (the build
// scripts glob gfx/*.c), active only under __linux__.
//
// FF_GFX_VWINDOW=1 (or WxH, default 1920x1080) gives Linux a virtual window: an offscreen B8G8R8A8 image that every
// present composes into exactly as the PS4's VideoOut swapchain image (overlay.h: the upscaler, the quick menu, the
// frame counter, the frame rate cap), written as PNG files to FF_GFX_VWINDOW_DIR (default build/live-linux/vwin):
// the first FF_GFX_VWINDOW_FIRST presents (3), every FF_GFX_VWINDOW_EVERY-th (60, 0: none), and with
// FF_GFX_VWINDOW_MENU=1 every present at which the quick menu's view changed (once it stopped sliding, the "Settings
// saved" note shown). (The instance then enables
// VK_KHR_surface, only so that the back end opens the window; nothing uses it.) FF_GFX_VWINDOW_COMPARE=1 writes each
// dumped present three times, scaled bilinearly, with FSR 1 and with nearest (win_<n>_{bilinear,fsr1,nearest}.png). With a window the back end's own
// frame files are off by default (FF_GFX_DUMP_FIRST / FF_GFX_DUMP_EVERY turn them on).
// FF_GFX_VWINDOW_RANGE=a-b also dumps every present from a to b (a-b/k: the pairs a, a+1, a+k, a+k+1, ...); @a-b[/k]
// takes seconds since the window opened instead (its log line gives the time), the pairs counted from the first present
// in that span. With frame generation on (gfx/framegen/framegen.h,
// setting framegen=fsr3) the frame generated before present n is composed the same way and dumped with it as
// win_<n>_gen.png (it lies between win_<n-1> and win_<n>).
#ifdef __linux__
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "gfx_platform.h"
#include "host.h"
#include "overlay.h"
#include "quickmenu.h"
#include "framegen/framegen.h"

PFN_vkGetInstanceProcAddr gfxp_vk_loader(void) {
    // FF_VK_LIB: a driver used without the loader (tools/driver_pc: the PS4 build of RADV on the PC)
    const char *name = plat_getenv("FF_VK_LIB");
    if (!name || !*name) name = "libvulkan.so.1";
    void *lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        rt_log("vk: cannot load %s: %s", name, dlerror());
        return NULL;
    }
    return (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
}

void gfxp_before_instance(void) {
    const char *e = plat_getenv("FF_GFX_ASTC");
    if (!(e && !strcmp(e, "0"))) setenv("vk_require_astc", "true", 0);   // RADV's driconf option; lavapipe ignores it
}

static int vwindow_wanted(void) {
    const char *e = plat_getenv("FF_GFX_VWINDOW");
    return e && *e && strcmp(e, "0");
}

uint32_t gfxp_instance_extensions(const char **names, uint32_t max) {
    if (!vwindow_wanted() || max < 1) return 0;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;   // (see the top: only so that gfxp_window_open is called)
    return 1;
}
uint32_t gfxp_device_extensions(const char **names, uint32_t max) { (void)names, (void)max; return 0; }

uint64_t gfxp_place_unit(void) { return 0x1000; }

int gfxp_guest_back(uint64_t a, uint64_t n) {
    // the runtime's own kind of guest memory (platform_linux.c: anonymous, NORESERVE, read/write)
    void *p = mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                   -1, 0);
    return p == (void *)(uintptr_t)a;
}

// ---- the virtual window
#define VW_FRAMES 2
static struct {
    int up;
    uint32_t w, h;
    VkImage img[VW_FRAMES];
    VkDeviceMemory mem[VW_FRAMES];
    VkImageView view[VW_FRAMES];
    VkBuffer rb;
    VkDeviceMemory rbm;
    uint8_t *rbmap;
    VkCommandPool pool;
    VkCommandBuffer cb[VW_FRAMES];
    VkFence fence[VW_FRAMES];
    uint64_t frame;
    int first, every, menu, compare;
    int64_t range_a, range_b, range_k;   // FF_GFX_VWINDOW_RANGE
    double range_ta, range_tb;           // (@: seconds since t0; range_first: the first present in that span)
    uint64_t t0, range_first;
    uint32_t menu_gen;
    int menu_pending;   // the view changed: dumped at the first present where it does not move
    char dir[256];
} V;

static int vw_buffer(VkDeviceSize size) {
    VkDevice dev = vk_ctx()->dev;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(dev, &bci, NULL, &V.rb) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, V.rb, &mr);
    const VkPhysicalDeviceMemoryProperties *m = &vk_ctx()->mem;
    int t = -1;
    for (uint32_t i = 0; i < m->memoryTypeCount && t < 0; i++)
        if ((mr.memoryTypeBits >> i & 1) && (m->memoryTypes[i].propertyFlags &
                                             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                                                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            t = (int)i;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t};
    return t >= 0 && vkAllocateMemory(dev, &mai, NULL, &V.rbm) == VK_SUCCESS &&
           vkBindBufferMemory(dev, V.rb, V.rbm, 0) == VK_SUCCESS &&
           vkMapMemory(dev, V.rbm, 0, VK_WHOLE_SIZE, 0, (void **)&V.rbmap) == VK_SUCCESS;
}

int gfxp_window_open(const GfxpVk *vk) {
    if (V.up || !vwindow_wanted()) return V.up;
    const char *e = plat_getenv("FF_GFX_VWINDOW");
    unsigned w = 1920, h = 1080;
    if (strchr(e, 'x') && sscanf(e, "%ux%u", &w, &h) != 2) w = 1920, h = 1080;
    if (w < 64 || h < 64 || w > 4096 || h > 4096) w = 1920, h = 1080;
    V.w = w, V.h = h;
    for (int i = 0; i < VW_FRAMES; i++)
        if (!ov_image(VK_FORMAT_B8G8R8A8_UNORM, w, h,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                      &V.img[i], &V.mem[i], &V.view[i])) {
            rt_log("gfx/linux: virtual window: cannot create its images");
            return 0;
        }
    if (!vw_buffer((VkDeviceSize)w * h * 4)) {
        rt_log("gfx/linux: virtual window: cannot create its readback buffer");
        return 0;
    }
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vk->qfam};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, VW_FRAMES};
    if (vkCreateCommandPool(vk->dev, &pci, NULL, &V.pool) != VK_SUCCESS) return 0;
    cai.commandPool = V.pool;
    if (vkAllocateCommandBuffers(vk->dev, &cai, V.cb) != VK_SUCCESS) return 0;
    for (int i = 0; i < VW_FRAMES; i++) {
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        if (vkCreateFence(vk->dev, &fci, NULL, &V.fence[i]) != VK_SUCCESS) return 0;
    }
    e = plat_getenv("FF_GFX_VWINDOW_FIRST");
    V.first = e ? atoi(e) : 3;
    e = plat_getenv("FF_GFX_VWINDOW_EVERY");
    V.every = e ? atoi(e) : 60;
    e = plat_getenv("FF_GFX_VWINDOW_MENU");
    V.menu = e && atoi(e) > 0;
    e = plat_getenv("FF_GFX_VWINDOW_COMPARE");
    V.compare = e && atoi(e) > 0;
    e = plat_getenv("FF_GFX_VWINDOW_RANGE");
    V.range_a = V.range_b = -1;
    V.range_k = 1;
    V.range_ta = V.range_tb = -1, V.t0 = plat_now_ns(), V.range_first = 0;
    if (e && *e == '@') {
        if (sscanf(e + 1, "%lf-%lf/%lld", &V.range_ta, &V.range_tb, (long long *)&V.range_k) < 2)
            V.range_ta = V.range_tb = -1;
    } else if (e && sscanf(e, "%lld-%lld/%lld", (long long *)&V.range_a, (long long *)&V.range_b, (long long *)&V.range_k) < 2)
        V.range_a = V.range_b = -1;
    if (V.range_k < 1) V.range_k = 1;
    e = plat_getenv("FF_GFX_VWINDOW_DIR");
    snprintf(V.dir, sizeof V.dir, "%s", e && *e ? e : "build/live-linux/vwin");
    plat_mkdir_p(V.dir);
    V.up = 1;
    rt_log("gfx/linux: virtual window %ux%u B8G8R8A8 -> %s (first %d, every %d%s)", w, h, V.dir, V.first, V.every,
           V.menu ? ", menu changes" : "");
    return 1;
}

// PNG of RGB rows (deflate stored blocks: no zlib on the link line)
static uint32_t crc_tab[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    if (!crc_tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1;
            crc_tab[i] = v;
        }
    c = ~c;
    while (n--) c = crc_tab[(c ^ *p++) & 0xff] ^ (c >> 8);
    return ~c;
}
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = (uint8_t)v; }

static int png_rgb(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h) {
    size_t row = (size_t)w * 3 + 1, raw = row * h, nblk = (raw + 65534) / 65535;
    size_t zlen = 2 + raw + nblk * 5 + 4;
    uint8_t *f = malloc(8 + 25 + 12 + zlen + 12);
    uint8_t *r = malloc(raw);
    if (!f || !r) return free(f), free(r), 0;
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *o = r + y * row;
        const uint8_t *s = bgra + (size_t)y * w * 4;
        *o++ = 0;
        for (uint32_t x = 0; x < w; x++, s += 4) *o++ = s[2], *o++ = s[1], *o++ = s[0];
    }
    for (size_t i = 0; i < raw; i++) a = (a + r[i]) % 65521, b = (b + a) % 65521;
    uint8_t *p = f;
    memcpy(p, "\x89PNG\r\n\x1a\n", 8), p += 8;
    put32(p, 13), memcpy(p + 4, "IHDR", 4), put32(p + 8, w), put32(p + 12, h);
    p[16] = 8, p[17] = 2, p[18] = p[19] = p[20] = 0;
    put32(p + 21, crc(0, p + 4, 17)), p += 25;
    put32(p, (uint32_t)zlen), memcpy(p + 4, "IDAT", 4);
    uint8_t *z = p + 8, *z0 = z;
    *z++ = 0x78, *z++ = 0x01;
    for (size_t off = 0; off < raw;) {
        size_t n = raw - off > 65535 ? 65535 : raw - off;
        *z++ = off + n == raw;
        *z++ = (uint8_t)n, *z++ = (uint8_t)(n >> 8), *z++ = (uint8_t)~n, *z++ = (uint8_t)(~n >> 8);
        memcpy(z, r + off, n), z += n, off += n;
    }
    put32(z, b << 16 | a), z += 4;
    put32(z, crc(0, z0 - 4, (size_t)(z - z0) + 4)), z += 4;
    p = z;
    put32(p, 0), memcpy(p + 4, "IEND", 4), put32(p + 8, crc(0, p + 4, 4)), p += 12;
    FILE *fh = fopen(path, "wb");
    int ok = fh && fwrite(f, 1, (size_t)(p - f), fh) == (size_t)(p - f);
    if (fh) fclose(fh);
    free(f);
    free(r);
    return ok;
}

static int vw_compose(uint32_t f, uint64_t n, VkImage src, VkFormat fmt, uint32_t w, uint32_t h, const int crop[4],
                      int dump, const char *suffix) {
    VkDevice dev = vk_ctx()->dev;
    VkCommandBuffer cb = V.cb[f];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    OvSource os = {src, fmt, w, h, {0, 0, 0, 0}}, gs;
    if (crop) memcpy(os.crop, crop, sizeof os.crop);
    OvTarget ot = {V.img[f], VK_FORMAT_B8G8R8A8_UNORM, V.w, V.h,
                   dump ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
                   dump ? VK_ACCESS_TRANSFER_READ_BIT : 0};
    // frame generation (framegen.h): framegen_record captures the real frame; the generated one is composed here
    // instead of it (suffix "_gen"), and vw_compose is then called again for the real one (framegen_record not again)
    int gen = 0;
    if (!strcmp(suffix, "_gen")) {
        if ((gen = framegen_record(cb, f, &os, &gs))) os = gs;
    } else {
        framegen_replace_real(&os);
    }   // (framegen_debug=generated_only)
    if (!strcmp(suffix, "_gen") && !gen) {   // only the capture: submitted without a picture
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        return vkQueueSubmit(vk_ctx()->queue, 1, &si, V.fence[f]) == VK_SUCCESS ? 2 : 0;
    }
    overlay_record(cb, f, &os, &ot);
    if (dump) {
        VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {V.w, V.h, 1}};
        vkCmdCopyImageToBuffer(cb, V.img[f], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.rb, 1, &bic);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    if (vkQueueSubmit(vk_ctx()->queue, 1, &si, V.fence[f]) != VK_SUCCESS) return 0;
    if (dump) {
        vkWaitForFences(dev, 1, &V.fence[f], VK_TRUE, 10000000000ull);
        char path[512];
        snprintf(path, sizeof path, "%s/win_%05llu%s.png", V.dir, (unsigned long long)n, suffix);
        int ok = png_rgb(path, V.rbmap, V.w, V.h);
        rt_log("gfx/linux: virtual window present %llu (%ux%u from %ux%u) -> %s%s%s", (unsigned long long)n, V.w, V.h, w, h,
               path, ok ? "" : " (write failed)", quickmenu_is_open() ? " [quick menu open]" : "");
    }
    return 1;
}

int gfxp_window_present(VkImage src, VkFormat fmt, uint32_t w, uint32_t h, const int crop[4]) {
    if (!V.up) return 0;
    VkDevice dev = vk_ctx()->dev;
    overlay_frame_pace(0);
    uint32_t f = (uint32_t)(V.frame % VW_FRAMES);
    uint64_t n = ++V.frame;
    if (vkWaitForFences(dev, 1, &V.fence[f], VK_TRUE, 10000000000ull) != VK_SUCCESS) return 0;
    vkResetFences(dev, 1, &V.fence[f]);
    int dump = (int64_t)n <= V.first || (V.every > 0 && n % (uint64_t)V.every == 0) ||
               ((int64_t)n >= V.range_a && (int64_t)n <= V.range_b &&
                (V.range_k <= 2 || ((int64_t)n - V.range_a) % V.range_k < 2));
    if (V.range_ta >= 0) {
        double t = (plat_now_ns() - V.t0) / 1e9;
        if (t >= V.range_ta && t <= V.range_tb) {
            if (!V.range_first) V.range_first = n;
            dump |= V.range_k <= 2 || (int64_t)(n - V.range_first) % V.range_k < 2;
        }
    }
    if (framegen_active()) {   // frame generation: the generated frame first (framegen.h), in this slot
        if (!vw_compose(f, n, src, fmt, w, h, crop, dump, "_gen")) return 0;
        vkWaitForFences(dev, 1, &V.fence[f], VK_TRUE, 10000000000ull), vkResetFences(dev, 1, &V.fence[f]);
    }
    if (V.menu) {
        uint32_t g = quickmenu_generation();
        if (g != V.menu_gen) V.menu_pending = 1;
        V.menu_gen = g;
        if (V.menu_pending && !quickmenu_animating()) dump = 1, V.menu_pending = 0;
    }
    static const char *const names[3] = {"bilinear", "fsr1", "nearest"};
    for (int pass = 0; pass < (dump && V.compare ? 3 : 1); pass++) {
        if (dump && V.compare) {
            overlay_debug_upscaler(pass);
            if (pass) vkWaitForFences(dev, 1, &V.fence[f], VK_TRUE, 10000000000ull), vkResetFences(dev, 1, &V.fence[f]);
        }
        char suffix[16] = "";
        if (dump && V.compare) snprintf(suffix, sizeof suffix, "_%s", names[pass]);
        if (!vw_compose(f, n, src, fmt, w, h, crop, dump, suffix)) return 0;
    }
    if (dump && V.compare) overlay_debug_upscaler(-1);
    return 1;
}

const char *gfxp_default_shader_pack(void) { return NULL; }   // Linux translates (or reads build/shader-cache)
const char *gfxp_default_miss_dir(void) { return NULL; }
#endif
