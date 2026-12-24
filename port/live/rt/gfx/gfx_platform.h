// The operating-system side of the graphics layer (vk_backend.c, gfx_shader.c): how Vulkan is loaded, what the
// instance and device need for a window, guest memory under placed GPU maps, the window itself, and file defaults.
//   Linux: gfx_platform_linux.c (in gfx/, compiled everywhere, active only under __linux__): libvulkan.so.1 through
//          dlopen, no window (presents are written as PNG files; FF_GFX_VWINDOW=1: a virtual window composed like the
//          PS4's, overlay.h), plain mmap for guest backing.
//   PS4:   platform/gfx_platform_ps4.c: ps4-kit's statically linked RADV (ps4kit_vk_get_instance_proc_addr), its WSI
//          (VK_KHR_surface + VK_EXT_headless_surface, a 1920x1080 B8G8R8A8 FIFO swapchain on VideoOut), direct memory.
// Everything here is called with the back end's lock held (one caller at a time).
#pragma once
#include <stdint.h>

#include "vkb.h"

// ---- Vulkan loading and the instance
// vkGetInstanceProcAddr of the platform's Vulkan, NULL when there is none (the caller stops with an error).
PFN_vkGetInstanceProcAddr gfxp_vk_loader(void);
// Before the instance exists: environment for the driver (driconf). Sets vk_require_astc=true unless FF_GFX_ASTC=0
// (RADV then offers ASTC through its own decode; drivers that do not read the option ignore it), and the PS4's Mesa
// shader cache folder.
void gfxp_before_instance(void);
// Instance and device extensions the platform's window needs (n of them into names, at most max); 0 without a window.
uint32_t gfxp_instance_extensions(const char **names, uint32_t max);
uint32_t gfxp_device_extensions(const char **names, uint32_t max);

// ---- guest memory under placed GPU maps (vk_backend.c "placed pools")
// The unit of a placed map's address and size on this platform: the runtime's page, 4 KiB on Linux, 16 KiB on the PS4
// (platform_ps4.c pages; RADV rounds allocations up to 16 KiB and maps them with sceKernelMapDirectMemory MAP_FIXED).
uint64_t gfxp_place_unit(void);
// Fresh zero-filled read/write memory at exactly [a, a+n), after a placed map there is gone (used when the runtime has
// no mem_guest_unbind, RT_HAVE_MEM_GUEST_REBIND). 1 on success.
int gfxp_guest_back(uint64_t a, uint64_t n);

// ---- window
typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    PFN_vkGetInstanceProcAddr gipa;
} GfxpVk;
// Opens the window once the device exists (enabled with gfxp_device_extensions). 1 when there is one.
int gfxp_window_open(const GfxpVk *vk);
// Shows the image (VK_IMAGE_LAYOUT_GENERAL, BLIT_SRC-capable colour format, w x h; crop: the NVN window's crop
// rectangle x, y, width, height, all of the image when width or height is 0 or crop is NULL) in the window, scaled to
// fit. The caller has submitted every earlier use of the image on the same queue. 1 when it was presented.
int gfxp_window_present(VkImage src, VkFormat fmt, uint32_t w, uint32_t h, const int crop[4]);

// ---- files
// The offline shader pack read when FF_SHADER_PACK is unset (tools/make_shader_pack.py); NULL: none by default.
const char *gfxp_default_shader_pack(void);
// Where a shader the pack lacks is written for tools/make_shader_pack.py when FF_SHADER_MISS_DIR is unset; NULL: nowhere.
const char *gfxp_default_miss_dir(void);
