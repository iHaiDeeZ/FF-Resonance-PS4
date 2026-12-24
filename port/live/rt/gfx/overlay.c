// The present compositor: overlay.h. Scaling (blit or FSR 1, fsr1.c), the quick menu (rt/quickmenu.c), the frame
// counter and the "Settings saved" note drawn over the window image, and the frame rate cap.
//
// Drawing: overlay_ui.c lays out the frame's shapes and glyphs (the menu in the game's own style, the counter, the
// note); one graphics pipeline (shaders/ui.vert/frag, dynamic rendering into the window image with LOAD, alpha
// blending) draws them as instances of a 4-vertex strip from a host-visible buffer per slot, with the font's signed
// distance field atlas (overlay_lato.h) sampled linearly. Only formats and features every Vulkan 1.3 device has (R8
// sampled, RGBA8 / BGRA8 colour attachments, no float16): the PS4's GFX7 RADV included. Nothing is recorded beyond
// the old blit while the menu, the note and the counter are all hidden.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx_platform.h"
#include "host.h"
#include "overlay.h"
#include "overlay_ui.h"
#include "quickmenu.h"
#include "settings.h"

#include "ui_frag_spv.h"
#include "ui_vert_spv.h"

// ---- settings, re-read when settings_generation moves
enum { UP_BILINEAR, UP_FSR1, UP_NEAREST };
enum { POS_TL, POS_TR, POS_BL, POS_BR };
static struct {
    int init;
    uint32_t gen;
    int counter;     // 0 off, 1 fps, 2 detailed
    int pos;
    int upscaler;
    float sharp;     // < 0: off
    int cap;         // fps, 0: unlocked
} C;

static void config(void) {
    uint32_t g = settings_generation();
    if (C.init && g == C.gen) return;
    C.init = 1;
    C.gen = g;
    const char *v = settings_get("fps_counter", "off");
    C.counter = !strcmp(v, "detailed") ? 2 : !strcmp(v, "fps") || !strcmp(v, "on") ? 1 : 0;
    v = settings_get("fps_position", "top_left");
    C.pos = !strcmp(v, "top_right") ? POS_TR : !strcmp(v, "bottom_left") ? POS_BL : !strcmp(v, "bottom_right") ? POS_BR
                                                                                                                 : POS_TL;
    v = settings_get("upscaler", "bilinear");
    C.upscaler = !strcmp(v, "fsr1") || !strcmp(v, "fsr") ? UP_FSR1 : !strcmp(v, "nearest") ? UP_NEAREST : UP_BILINEAR;
    v = settings_get("sharpness", "0.2");
    C.sharp = !strcmp(v, "off") ? -1.f : (float)atof(v);
    if (C.sharp > 2.f) C.sharp = 2.f;
    v = settings_get("fps_cap", "60");
    C.cap = !strcmp(v, "unlocked") || !strcmp(v, "0") ? 0 : atoi(v) > 0 ? atoi(v) : 60;
    rt_log("overlay: frame counter %s (%s), upscaler %s, FSR sharpening %s, frame rate cap %s",
           C.counter == 2 ? "detailed" : C.counter ? "fps" : "off", settings_get("fps_position", "top_left"),
           C.upscaler == UP_FSR1 ? "FSR 1" : C.upscaler == UP_NEAREST ? "nearest" : "bilinear",
           settings_get("sharpness", "0.2"), settings_get("fps_cap", "60"));
}

static int g_force_up = -1;   // overlay_debug_upscaler
void overlay_debug_upscaler(int u) { g_force_up = u; }

// ---- frame times
#define NT 256
static struct {
    uint64_t t[NT];
    uint64_t n;
    uint64_t next_deadline;
    uint64_t shown_at;
    float fps, ms, ms_min, ms_max;
} T;

void overlay_frame_pace(int vsync_on) {
    config();
    uint64_t now = plat_now_ns();
    int cap = C.cap;
    if (cap > 0 && !(vsync_on && cap >= 60)) {   // (FIFO already holds 60 on a 60 Hz display)
        uint64_t period = 1000000000ull / (uint64_t)cap;
        if (T.next_deadline && now < T.next_deadline) {
            plat_sleep_ns(T.next_deadline - now);
            now = plat_now_ns();
        }
        // the next deadline from this one, not from now: the long-run rate stays the cap; late by a period: restart
        T.next_deadline = T.next_deadline && now < T.next_deadline + period ? T.next_deadline + period : now + period;
    } else {
        T.next_deadline = 0;
    }
    T.t[T.n++ % NT] = now;
    if (now - T.shown_at >= 250000000ull && T.n > 2) {   // the counter's numbers, 4 times a second
        T.shown_at = now;
        uint64_t last = T.t[(T.n - 1) % NT], first = last;
        uint64_t k = 1, lo = UINT64_MAX, hi = 0;
        while (k < T.n && k < NT) {
            uint64_t a = T.t[(T.n - 1 - k) % NT], b = T.t[(T.n - k) % NT];
            if (last - a > 1000000000ull) break;
            uint64_t d = b - a;
            lo = d < lo ? d : lo;
            hi = d > hi ? d : hi;
            first = a;
            k++;
        }
        if (last > first && k > 1) {
            T.fps = (float)((double)(k - 1) * 1e9 / (double)(last - first));
            T.ms = 1000.f / T.fps;
            T.ms_min = lo / 1e6f;
            T.ms_max = hi / 1e6f;
        }
    }
}

// The detailed counter's lines; the performance work defines the real one (gfx/perf_stats.c): FPS, CPU / GPU ms,
// draws. Without it, what the presents show.
__attribute__((weak)) void perf_stats_text(char *buf, size_t n) {
    snprintf(buf, n, "%llu presents", (unsigned long long)T.n);
}
// More lines when their modules are built in: frame generation's state (gfx/framegen/framegen.h) and the GPU's
// slowest render passes (rt/diag/diag.h, with diag_gpu_passes on).
extern void framegen_status(char *buf, size_t n) __attribute__((weak));
extern int diag_gpu_text(char *buf, size_t n) __attribute__((weak));

static void counter_text(char *buf, size_t n) {
    perf_stats_text(buf, n);
    size_t len = strlen(buf);
    if (framegen_status && len + 2 < n) {
        char fg[128] = "";
        framegen_status(fg, sizeof fg);
        if (fg[0]) len += (size_t)snprintf(buf + len, n - len, "%s%s", len ? "\n" : "", fg);
    }
    if (diag_gpu_text && len < n && len + 2 < n) {
        char gp[512] = "";
        if (diag_gpu_text(gp, sizeof gp) > 0) {
            int lines = 0;   // the first six
            for (char *p = gp; *p; p++)
                if (*p == '\n' && ++lines == 6) *p = 0;
            size_t e = strlen(gp);
            while (e && gp[e - 1] == '\n') gp[--e] = 0;
            if (e) snprintf(buf + len, n - len, "%s%s", len ? "\n" : "", gp);
        }
    }
}

// ---- Vulkan objects
typedef OvInst Inst;
_Static_assert(sizeof(Inst) == 64, "ui.vert's instance layout");
#define MAX_INST 4096

static struct {
    int tried, ok, font_ready, stage_left;
    uint32_t font_w, font_h;
    VkSampler sampler;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkFormat pipe_fmt;
    VkShaderModule vs, fs;
    VkImage font;
    VkDeviceMemory font_mem;
    VkImageView font_view;
    VkBuffer font_stage;
    VkDeviceMemory font_stage_mem;
    VkBuffer ibuf[OV_SLOTS];
    VkDeviceMemory imem[OV_SLOTS];
    Inst *imap[OV_SLOTS];
    VkImageView src_view[OV_SLOTS], dst_view[OV_SLOTS];
    int logged_first, logged_full;
    uint64_t last_ns;
} O;

static int mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkCtx *c = vk_ctx();
    for (uint32_t i = 0; i < c->mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (c->mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

int ov_image(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem,
             VkImageView *view) {
    VkDevice dev = vk_ctx()->dev;
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = (VkExtent3D){w, h, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    if (vkCreateImage(dev, &ici, NULL, img) != VK_SUCCESS) return *img = VK_NULL_HANDLE, 0;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, *img, &mr);
    int t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = mem_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t};
    if (t < 0 || vkAllocateMemory(dev, &mai, NULL, mem) != VK_SUCCESS) {
        *mem = VK_NULL_HANDLE;
        ov_image_free(img, mem, view);
        return 0;
    }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, *img, VK_IMAGE_VIEW_TYPE_2D, fmt,
                                {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkBindImageMemory(dev, *img, *mem, 0) != VK_SUCCESS || vkCreateImageView(dev, &vi, NULL, view) != VK_SUCCESS) {
        *view = VK_NULL_HANDLE;
        ov_image_free(img, mem, view);
        return 0;
    }
    return 1;
}

void ov_image_free(VkImage *img, VkDeviceMemory *mem, VkImageView *view) {
    VkDevice dev = vk_ctx()->dev;
    if (*view) vkDestroyImageView(dev, *view, NULL);
    if (*img) vkDestroyImage(dev, *img, NULL);
    if (*mem) vkFreeMemory(dev, *mem, NULL);
    *view = VK_NULL_HANDLE, *img = VK_NULL_HANDLE, *mem = VK_NULL_HANDLE;
}

void ov_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss,
                VkAccessFlags sa, VkPipelineStageFlags ds, VkAccessFlags da) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, sa, da, from, to, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

static int host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf, VkDeviceMemory *mem, void **map) {
    VkDevice dev = vk_ctx()->dev;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(dev, &bci, NULL, buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, *buf, &mr);
    int t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t};
    if (t < 0 || vkAllocateMemory(dev, &mai, NULL, mem) != VK_SUCCESS) return 0;
    if (vkBindBufferMemory(dev, *buf, *mem, 0) != VK_SUCCESS || vkMapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, map) != VK_SUCCESS)
        return 0;
    return 1;
}

// What the ABOUT tab shows of the device and the shader pack (once)
static void about_info(void) {
    VkCtx *c = vk_ctx();
    char buf[96];
    snprintf(buf, sizeof buf, "%s \xc2\xb7 Vulkan %u.%u", c->props.deviceName, VK_API_VERSION_MAJOR(c->props.apiVersion),
             VK_API_VERSION_MINOR(c->props.apiVersion));
    quickmenu_set_info(QM_INFO_GPU, buf);
    const char *pk = plat_getenv("FF_SHADER_PACK");
    if (!pk) pk = gfxp_default_shader_pack();
    PlatFile *f = pk && *pk && strcmp(pk, "0") ? plat_open(pk, 0) : NULL;
    uint8_t h[20];
    if (f && plat_pread(f, h, sizeof h, 0) == (int64_t)sizeof h && !memcmp(h, "FFSPACK1", 8)) {
        uint32_t ns;
        memcpy(&ns, h + 16, 4);
        snprintf(buf, sizeof buf, "%u in the pack \xc2\xb7 %.1f MiB", ns, plat_file_size(f) / 1048576.0);
        quickmenu_set_info(QM_INFO_SHADERS, buf);
    }
    if (f) plat_close(f);
}

static int init(void) {
    O.tried = 1;
    VkDevice dev = vk_ctx()->dev;
    about_info();
    // the font: its distance field from the hexadecimal text
    void *p = NULL;
    ovui_font(&O.font_w, &O.font_h);
    if (!host_buffer((VkDeviceSize)O.font_w * O.font_h, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &O.font_stage, &O.font_stage_mem, &p))
        goto fail;
    ovui_font_texels(p);
    if (!ov_image(VK_FORMAT_R8_UNORM, O.font_w, O.font_h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  &O.font, &O.font_mem, &O.font_view))
        goto fail;
    for (int i = 0; i < OV_SLOTS; i++)
        if (!host_buffer(sizeof(Inst) * MAX_INST, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &O.ibuf[i], &O.imem[i],
                         (void **)&O.imap[i]))
            goto fail;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    if (vkCreateSampler(dev, &si, NULL, &O.sampler) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(dev, &dci, NULL, &O.dsl) != VK_SUCCESS ||
        vkCreateDescriptorPool(dev, &pci, NULL, &O.pool) != VK_SUCCESS)
        goto fail;
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &O.dsl, 1, &pr};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, O.pool, 1, &O.dsl};
    if (vkCreatePipelineLayout(dev, &li, NULL, &O.layout) != VK_SUCCESS ||
        vkAllocateDescriptorSets(dev, &ai, &O.set) != VK_SUCCESS)
        goto fail;
    VkDescriptorImageInfo ii = {O.sampler, O.font_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, O.set, 0, 0, 1,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, NULL, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof ui_vert_spv, ui_vert_spv};
    if (vkCreateShaderModule(dev, &mi, NULL, &O.vs) != VK_SUCCESS) goto fail;
    mi.codeSize = sizeof ui_frag_spv;
    mi.pCode = ui_frag_spv;
    if (vkCreateShaderModule(dev, &mi, NULL, &O.fs) != VK_SUCCESS) goto fail;
    rt_log("overlay: quick menu, frame counter and note ready (font atlas %ux%u, %u shapes per frame at most)",
           O.font_w, O.font_h, MAX_INST);
    return O.ok = 1;
fail:
    rt_log("overlay: cannot create its Vulkan objects: no quick menu or frame counter on screen");
    return 0;
}

static VkPipeline pipeline(VkFormat fmt) {
    if (O.pipe && O.pipe_fmt == fmt) return O.pipe;
    VkDevice dev = vk_ctx()->dev;
    if (O.pipe) {
        vkQueueWaitIdle(vk_ctx()->queue);
        vkDestroyPipeline(dev, O.pipe, NULL);
        O.pipe = VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, O.vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, O.fs, "main", NULL}};
    VkVertexInputBindingDescription vb = {0, sizeof(Inst), VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription va[6] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                               {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16},
                                               {2, 0, VK_FORMAT_R8G8B8A8_UNORM, 32},
                                               {3, 0, VK_FORMAT_R8G8B8A8_UNORM, 36},
                                               {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 40},
                                               {5, 0, VK_FORMAT_R32G32_SFLOAT, 56}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &vb,
                                               6, va};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                              VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                              0xf};
    VkPipelineColorBlendStateCreateInfo bs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE,
                                              VK_LOGIC_OP_COPY, 1, &ba, {0}};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &fmt,
                                         VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
    gci.stageCount = 2;
    gci.pStages = st;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vps;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pColorBlendState = &bs;
    gci.pDynamicState = &ds;
    gci.layout = O.layout;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &O.pipe) != VK_SUCCESS) {
        rt_log("overlay: cannot create the pipeline for format %d", (int)fmt);
        O.pipe = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    O.pipe_fmt = fmt;
    return O.pipe;
}

int overlay_record(VkCommandBuffer cb, unsigned slot, const OvSource *s, const OvTarget *t) {
    VkCtx *c = vk_ctx();
    if (!c) return 0;
    if (!O.tried) init();
    config();
    slot %= OV_SLOTS;
    VkDevice dev = c->dev;
    if (O.src_view[slot]) vkDestroyImageView(dev, O.src_view[slot], NULL), O.src_view[slot] = VK_NULL_HANDLE;
    if (O.dst_view[slot]) vkDestroyImageView(dev, O.dst_view[slot], NULL), O.dst_view[slot] = VK_NULL_HANDLE;
    if (O.stage_left && !--O.stage_left) {   // every slot's work since the font's upload has finished: its staging goes
        vkDestroyBuffer(dev, O.font_stage, NULL), vkFreeMemory(dev, O.font_stage_mem, NULL);
        O.font_stage = VK_NULL_HANDLE, O.font_stage_mem = VK_NULL_HANDLE;
    }
    int crop[4] = {0, 0, (int)s->w, (int)s->h};
    if (s->crop[2] > 0 && s->crop[3] > 0) {
        int x0 = s->crop[0], y0 = s->crop[1], x1 = s->crop[0] + s->crop[2], y1 = s->crop[1] + s->crop[3];
        if (x1 > (int)s->w) x1 = (int)s->w;
        if (y1 > (int)s->h) y1 = (int)s->h;
        if (!(x0 < 0 || y0 < 0 || x0 >= x1 || y0 >= y1)) crop[0] = x0, crop[1] = y0, crop[2] = x1 - x0, crop[3] = y1 - y0;
    }
    const VkPipelineStageFlags XF = VK_PIPELINE_STAGE_TRANSFER_BIT, CS = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               CA = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // the game's writes to its image before the reads here; the window image's last use (presented) before the writes
    ov_barrier(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, ALL, VK_ACCESS_MEMORY_WRITE_BIT, XF | CS,
               VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
    ov_barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ALL, 0, XF,
               VK_ACCESS_TRANSFER_WRITE_BIT);
    if (!O.logged_first) {
        O.logged_first = 1;
        rt_log("overlay: first composition: %ux%u (crop %d,%d %dx%d, format %d) -> %ux%u (format %d)", s->w, s->h,
               crop[0], crop[1], crop[2], crop[3], (int)s->fmt, t->w, t->h, (int)t->fmt);
    }
    // 1. scale
    int scaled = 0, up = g_force_up >= 0 ? g_force_up : C.upscaler;
    if (up == UP_FSR1) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, s->img, VK_IMAGE_VIEW_TYPE_2D, s->fmt,
                                    {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                     VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE},
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImage out = VK_NULL_HANDLE;
        if (vkCreateImageView(dev, &vi, NULL, &O.src_view[slot]) != VK_SUCCESS) O.src_view[slot] = VK_NULL_HANDLE;
        else if (fsr1_record(cb, slot, O.src_view[slot], s->w, s->h, crop, t->w, t->h, C.sharp, &out)) {
            VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)t->w, (int32_t)t->h, 1}},
                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)t->w, (int32_t)t->h, 1}}};
            vkCmdBlitImage(cb, out, VK_IMAGE_LAYOUT_GENERAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                           VK_FILTER_NEAREST);
            scaled = 1;
        }
    }
    if (!scaled) {
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {{crop[0], crop[1], 0}, {crop[0] + crop[2], crop[1] + crop[3], 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)t->w, (int32_t)t->h, 1}}};
        vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                       up == UP_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    // later work that writes the game's image waits for the reads here
    ov_barrier(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XF | CS, 0, ALL, 0);
    // 2. the menu, the note and the counter: only while one of them shows
    static QmView v;
    int menu = quickmenu_view(&v);
    uint64_t now = plat_now_ns();
    float dt = O.last_ns ? (float)((double)(now - O.last_ns) / 1e9) : 0.f;
    O.last_ns = now;
    if (dt > 0.1f) dt = 0.1f;
    VkPipeline pipe = VK_NULL_HANDLE;
    if ((menu || C.counter) && O.ok) pipe = pipeline(t->fmt);
    VkImageViewCreateInfo dvi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, t->img, VK_IMAGE_VIEW_TYPE_2D, t->fmt,
                                 {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (pipe && vkCreateImageView(dev, &dvi, NULL, &O.dst_view[slot]) != VK_SUCCESS) {
        O.dst_view[slot] = VK_NULL_HANDLE;
        pipe = VK_NULL_HANDLE;
    }
    if (pipe) {
        char perf[1024] = "";
        if (C.counter == 2) counter_text(perf, sizeof perf);
        OvCounter oc = {C.counter, C.pos, T.fps, T.ms, T.ms_min, T.ms_max, T.t, T.n, NT, perf};
        int full = 0;
        uint32_t n = ovui_build(O.imap[slot], MAX_INST, &v, &oc, (float)t->w, (float)t->h, dt, &full);
        if (full && !O.logged_full) O.logged_full = 1, rt_log("overlay: more than %u shapes in a frame: the rest not drawn", MAX_INST);
        if (!O.font_ready) {   // the atlas, once; its staging buffer is freed when every slot has come round
            ov_barrier(cb, O.font, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ALL, 0, XF,
                       VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {O.font_w, O.font_h, 1}};
            vkCmdCopyBufferToImage(cb, O.font_stage, O.font, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            ov_barrier(cb, O.font, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, XF,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            O.font_ready = 1;
            O.stage_left = OV_SLOTS + 1;
        }
        ov_barrier(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, XF,
                   VK_ACCESS_TRANSFER_WRITE_BIT, CA, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = O.dst_view[slot];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = (VkRect2D){{0, 0}, {t->w, t->h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb, &ri);
        VkViewport vp = {0, 0, (float)t->w, (float)t->h, 0, 1};
        VkRect2D sc = {{0, 0}, {t->w, t->h}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, O.layout, 0, 1, &O.set, 0, NULL);
        float pc[2] = {2.f / t->w, 2.f / t->h};
        vkCmdPushConstants(cb, O.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 8, pc);
        VkDeviceSize off = 0;
        vkCmdBindVertexBuffers2(cb, 0, 1, &O.ibuf[slot], &off, NULL, NULL);
        if (n) vkCmdDraw(cb, 4, n, 0, 0);
        vkCmdEndRendering(cb);
        ov_barrier(cb, t->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, t->final_layout, CA,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, t->final_access ? XF : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                   t->final_access);
    } else {
        ov_barrier(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, t->final_layout, XF, VK_ACCESS_TRANSFER_WRITE_BIT,
                   t->final_access ? XF : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, t->final_access);
    }
    return 1;
}
