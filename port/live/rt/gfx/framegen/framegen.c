// Frame generation (framegen.h): FF Resonance's own host code. The pass plan:
//
//   capture (replay command buffer, framegen_pass_end):
//     velocity   UE's R16G16 UNORM velocity target -> vel (copy), its depth -> depth buffer (copy of the depth aspect)
//     pre-UI     the presented window texture after the first pass that drew into it in the frame -> cap[] (blit)
//   per real frame B (present command buffer, framegen_record):
//     col[cur]  <- B (blit to RGBA8), pre[cur] <- cap (copy), motion[cur] <- fg_prep(vel, depth)
//     luma[cur][0..NL-1] <- of_luma, of_down; scene change: of_scd, of_scd_fin (every frame: its history)
//   when A (cur ^ 1) is there and the gap is short:
//     flow: of_search from the coarsest level down, of_scale between levels, of_filter -> flowf (B -> A)
//     fields: fill 0, fg_scatter (game vectors at t = 1/2), fg_of_scatter (flow at t = 1/2)
//     fg_resolve -> gen
// Sizes: W x H the game's frame (1280x720 handheld, 1920x1080 docked), motion at the velocity target's size, flow
// luma at W/2 (W/4 with framegen_flow=quarter), 4 levels, 8x8 blocks. Memory at 720p about 30 MiB, at 1080p 60 MiB.
// GPU time: timestamps around the passes of each generated frame, logged as an average every 10 s.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "framegen.h"
#include "host.h"
#include "settings.h"

#include "fg_of_scatter_comp_spv.h"
#include "fg_prep_comp_spv.h"
#include "fg_check_comp_spv.h"
#include "fg_resolve_comp_spv.h"
#include "fg_scatter_comp_spv.h"
#include "of_down_comp_spv.h"
#include "of_filter_comp_spv.h"
#include "of_luma_comp_spv.h"
#include "of_scale_comp_spv.h"
#include "of_scd_comp_spv.h"
#include "of_scd_fin_comp_spv.h"
#include "of_search_comp_spv.h"

#define FG_SLOTS OV_SLOTS
#define NL 4      // optical flow levels
#define NCAP 3    // pre-UI captures (window textures the game draws into in turn)
#define NPRES 4   // window textures seen presented

// ---- settings
enum { UI_AUTO, UI_MASK, UI_NONE };
enum { DBG_OFF, DBG_VECTORS, DBG_UI, DBG_FLOW, DBG_RULES, DBG_GENONLY };
static struct {
    int init;
    uint32_t gen;
    int on, ui, debug, flow_div, game_motion, check_motion;
    double max_gap_ms;
} C;

static void config(void) {
    uint32_t g = settings_generation();
    if (C.init && g == C.gen) return;
    int was_on = C.on, first = !C.init;
    C.init = 1;
    C.gen = g;
    const char *v = settings_get("framegen", "off");
    C.on = !strcmp(v, "fsr3") || !strcmp(v, "on") || !strcmp(v, "1");
    v = settings_get("framegen_ui", "auto");
    C.ui = !strcmp(v, "mask") ? UI_MASK : !strcmp(v, "none") ? UI_NONE : UI_AUTO;
    v = settings_get("framegen_debug", "off");
    C.debug = !strcmp(v, "vectors") ? DBG_VECTORS : !strcmp(v, "ui") ? DBG_UI : !strcmp(v, "flow") ? DBG_FLOW
            : !strcmp(v, "rules") ? DBG_RULES : !strcmp(v, "generated_only") ? DBG_GENONLY : DBG_OFF;
    C.flow_div = !strcmp(settings_get("framegen_flow", "half"), "quarter") ? 4 : 2;
    v = settings_get("framegen_motion", "game");
    C.game_motion = strcmp(v, "flow") != 0;
    C.check_motion = strcmp(v, "game_unchecked") != 0;
    C.max_gap_ms = settings_get_float("framegen_max_gap", 80.f);
    if (C.max_gap_ms < 20) C.max_gap_ms = 20;
    if (first ? C.on : C.on != was_on || C.on)
        rt_log("framegen: %s (UI %s, motion %s, flow at 1/%d, debug %s, no frame across gaps over %.0f ms)",
               C.on ? "FSR 3 frame generation on" : "off", settings_get("framegen_ui", "auto"),
               !C.game_motion ? "optical flow only" : C.check_motion ? "game vectors (checked) + optical flow"
                                                     : "game vectors (unchecked) + optical flow", C.flow_div,
               settings_get("framegen_debug", "off"), C.max_gap_ms);
}

// ---- Vulkan objects
typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
} Img;
typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
    void *map;
} Buf;

enum { S_PREP, S_CHECK, S_LUMA, S_DOWN, S_SCD, S_SCDF, S_SEARCH, S_SCALE, S_FILTER, S_GSCAT, S_OSCAT, S_RESOLVE, S_N };
// descriptor sets per slot: one per dispatch of a frame
enum { P_PREP, P_CHECK, P_LUMA, P_DOWN, P_SCD = P_DOWN + NL - 1, P_SCDF, P_SEARCH, P_SCALE = P_SEARCH + NL, P_FILTER = P_SCALE + NL - 1,
       P_GSCAT, P_OSCAT, P_RESOLVE, P_N };

typedef struct {
    int32_t a[4], b[4];
    float f[4], g[4];
} FgPc;

typedef struct {
    VkImageView s[6];   // bindings 0..5
    VkImageView st[3];  // 6..8
    VkBuffer b[5];      // 9..13
    VkImageView s14;    // 14 (sampled)
} Binds;

static struct {
    int tried, ok;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe[S_N];
    VkSampler lin;
    VkDescriptorPool pool;
    VkDescriptorSet set[FG_SLOTS][P_N];
    VkQueryPool qp;
    int ts_ok, ts_pending[FG_SLOTS];
    double ts_period_ns;
    uint64_t ts_mask;
    // frame size resources
    uint32_t W, H, LW[NL], LH[NL], BW[NL], BH[NL];
    int flow_div;
    Img col[2], pre[2], gen, luma[2][NL], flow[NL], pred[NL], flowf, dummy;
    Buf gfx, gfy, ofx, ofy, scd, hist, tiles;
    int fresh;   // images made since the last record: to GENERAL first
    // motion (velocity size)
    uint32_t MW, MH;
    float mvp[4];   // the view rectangle of the newest motion (G.vvp when it was made)
    Img motion[2];
    int motion_ok[2];
    int motion_fresh;
    // captures, written by framegen_pass_end during the replay of frame seq
    uint64_t seq;
    Img vel;
    uint32_t VW, VH;
    float vvp[4];   // the velocity pass's view rectangle (x, y, w, h in its texels)
    int vel_fresh;
    uint64_t vel_seq;
    Buf depth;
    uint32_t DW, DH;
    int dkind;   // 2: 32-bit float, 4: 16-bit UNORM
    uint64_t depth_seq;
    FgImage last_depth;   // the latest depth target of the frame being replayed
    struct {
        VkImage key;
        Img copy;
        uint32_t w, h;
        uint64_t first_seq, cap_seq, used;
        uint32_t first_draws, later_passes, later_draws;
        int fresh;
    } cap[NCAP];
    VkImage presented[NPRES];
    int npres;
    // history
    int cur, have_prev, pre_ok[2];
    uint64_t last_real_ns;
    int last_generated;
    OvSource last_gen;
    // stats
    uint64_t n_real, n_gen, n_gap, n_vel, n_pre, n_ts;
    double ts_sum_ms, last_ms, fps_real, fps_out;
    uint64_t stats_t0, stats_real0, stats_gen0;
    uint32_t cuts0, checked0, rejected0;
    int logged_vel, logged_pre, logged_gen;
} G;

static int mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkCtx *c = vk_ctx();
    for (uint32_t i = 0; i < c->mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (c->mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

static int buf_make(Buf *b, VkDeviceSize size, VkBufferUsageFlags usage, int host) {
    VkDevice dev = vk_ctx()->dev;
    memset(b, 0, sizeof *b);
    size = (size + 255) & ~(VkDeviceSize)255;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(dev, &bci, NULL, &b->buf) != VK_SUCCESS) return b->buf = VK_NULL_HANDLE, 0;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b->buf, &mr);
    int t = host ? mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                 : mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = mem_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t};
    if (t < 0 || vkAllocateMemory(dev, &mai, NULL, &b->mem) != VK_SUCCESS || vkBindBufferMemory(dev, b->buf, b->mem, 0) != VK_SUCCESS) {
        if (b->mem) vkFreeMemory(dev, b->mem, NULL);
        vkDestroyBuffer(dev, b->buf, NULL);
        memset(b, 0, sizeof *b);
        return 0;
    }
    if (host && vkMapMemory(dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS) b->map = NULL;
    if (b->map) memset(b->map, 0, (size_t)size);
    b->size = size;
    return 1;
}

static void buf_free(Buf *b) {
    VkDevice dev = vk_ctx()->dev;
    if (b->buf) vkDestroyBuffer(dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(dev, b->mem, NULL);   // (unmapped with it)
    memset(b, 0, sizeof *b);
}

static int img_make(Img *i, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    return ov_image(fmt, w ? w : 1, h ? h : 1, usage, &i->img, &i->mem, &i->view);
}
static void img_free(Img *i) { ov_image_free(&i->img, &i->mem, &i->view); }

static void to_general(VkCommandBuffer cb, VkImage img) {
    ov_barrier(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

// every earlier write (compute, transfer) before every later read or write
static void bar(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                              VK_ACCESS_TRANSFER_WRITE_BIT};
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(cb, st, st, 0, 1, &mb, 0, NULL, 0, NULL);
}

static VkPipeline make_pipe(VkDevice dev, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL};
    ci.layout = G.layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(dev, m, NULL);
    return p;
}

static int init(void) {
    G.tried = 1;
    VkCtx *c = vk_ctx();
    VkDevice dev = c->dev;
    if (!c->feat.shaderStorageImageWriteWithoutFormat) {
        rt_log("framegen: off: the device has no shaderStorageImageWriteWithoutFormat");
        return 0;
    }
    static const VkFormat need[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R16G16_SFLOAT,
                                    VK_FORMAT_R16G16B16A16_SFLOAT};
    for (size_t i = 0; i < sizeof need / sizeof *need; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, need[i], &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
            !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
            rt_log("framegen: off: format %d is not a filterable storage image here", (int)need[i]);
            return 0;
        }
    }
    VkDescriptorSetLayoutBinding b[15];
    for (uint32_t i = 0; i < 15; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, i < 6 || i == 14 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                   : i < 9 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                              1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 15, b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FgPc)};
    if (vkCreateDescriptorSetLayout(dev, &dci, NULL, &G.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &G.dsl, 1, &pr};
    if (vkCreatePipelineLayout(dev, &li, NULL, &G.layout) != VK_SUCCESS) goto fail;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &si, NULL, &G.lin) != VK_SUCCESS) goto fail;
    uint32_t nsets = FG_SLOTS * P_N;
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nsets * 7},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, nsets * 3},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nsets * 5}};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, nsets, 3, ps};
    if (vkCreateDescriptorPool(dev, &pci, NULL, &G.pool) != VK_SUCCESS) goto fail;
    for (int s = 0; s < FG_SLOTS; s++) {
        VkDescriptorSetLayout l[P_N];
        for (int i = 0; i < P_N; i++) l[i] = G.dsl;
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, G.pool, P_N, l};
        if (vkAllocateDescriptorSets(dev, &ai, G.set[s]) != VK_SUCCESS) goto fail;
    }
#define PIPE(k, name) G.pipe[k] = make_pipe(dev, name, sizeof name)
    PIPE(S_PREP, fg_prep_comp_spv);
    PIPE(S_CHECK, fg_check_comp_spv);
    PIPE(S_LUMA, of_luma_comp_spv);
    PIPE(S_DOWN, of_down_comp_spv);
    PIPE(S_SCD, of_scd_comp_spv);
    PIPE(S_SCDF, of_scd_fin_comp_spv);
    PIPE(S_SEARCH, of_search_comp_spv);
    PIPE(S_SCALE, of_scale_comp_spv);
    PIPE(S_FILTER, of_filter_comp_spv);
    PIPE(S_GSCAT, fg_scatter_comp_spv);
    PIPE(S_OSCAT, fg_of_scatter_comp_spv);
    PIPE(S_RESOLVE, fg_resolve_comp_spv);
#undef PIPE
    for (int i = 0; i < S_N; i++)
        if (!G.pipe[i]) {
            rt_log("framegen: off: compute pipeline %d could not be created", i);
            goto fail;
        }
    // GPU time: two timestamps per slot
    G.ts_period_ns = c->props.limits.timestampPeriod;
    uint32_t qfn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &qfn, NULL);
    VkQueueFamilyProperties qf[16];
    if (qfn > 16) qfn = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(c->phys, &qfn, qf);
    uint32_t bits = c->qfam < qfn ? qf[c->qfam].timestampValidBits : 0;
    if (bits && G.ts_period_ns > 0) {
        VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP,
                                     FG_SLOTS * 2, 0};
        G.ts_ok = vkCreateQueryPool(dev, &qci, NULL, &G.qp) == VK_SUCCESS;
        G.ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    }
    if (!buf_make(&G.scd, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1) ||
        !buf_make(&G.hist, 9 * 64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0))
        goto fail;
    if (!img_make(&G.dummy, VK_FORMAT_R16G16_SFLOAT, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        goto fail;
    G.fresh = 1;
    rt_log("framegen: ready (%d compute passes per generated frame, GPU timestamps %s)", P_N, G.ts_ok ? "on" : "off");
    return G.ok = 1;
fail:
    rt_log("framegen: cannot create its Vulkan objects: no frame generation");
    return 0;
}

// ---- frame size resources
static void free_sized(void) {
    for (int k = 0; k < 2; k++) {
        img_free(&G.col[k]), img_free(&G.pre[k]);
        for (int l = 0; l < NL; l++) img_free(&G.luma[k][l]);
    }
    for (int l = 0; l < NL; l++) img_free(&G.flow[l]), img_free(&G.pred[l]);
    img_free(&G.flowf), img_free(&G.gen);
    buf_free(&G.ofx), buf_free(&G.ofy);
    G.W = G.H = 0;
}

static int ensure_size(uint32_t w, uint32_t h) {
    if (G.W == w && G.H == h && G.flow_div == C.flow_div) return 1;
    if (G.W) vkQueueWaitIdle(vk_ctx()->queue);   // earlier presents may still read them
    free_sized();
    G.have_prev = 0;
    const VkImageUsageFlags RW = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags COL = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    int ok = 1;
    for (int k = 0; k < 2; k++) {
        ok &= img_make(&G.col[k], VK_FORMAT_R8G8B8A8_UNORM, w, h, COL);
        ok &= img_make(&G.pre[k], VK_FORMAT_R8G8B8A8_UNORM, w, h, COL);
    }
    ok &= img_make(&G.gen, VK_FORMAT_R8G8B8A8_UNORM, w, h, RW | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    uint32_t lw = (w + C.flow_div - 1) / C.flow_div, lh = (h + C.flow_div - 1) / C.flow_div;
    for (int l = 0; l < NL; l++) {
        G.LW[l] = lw ? lw : 1, G.LH[l] = lh ? lh : 1;
        G.BW[l] = (G.LW[l] + 7) / 8, G.BH[l] = (G.LH[l] + 7) / 8;
        for (int k = 0; k < 2; k++) ok &= img_make(&G.luma[k][l], VK_FORMAT_R8_UNORM, G.LW[l], G.LH[l], RW);
        ok &= img_make(&G.flow[l], VK_FORMAT_R16G16_SFLOAT, G.BW[l], G.BH[l], RW);
        ok &= img_make(&G.pred[l], VK_FORMAT_R16G16_SFLOAT, G.BW[l], G.BH[l], RW);
        lw = (lw + 1) / 2, lh = (lh + 1) / 2;
    }
    ok &= img_make(&G.flowf, VK_FORMAT_R16G16_SFLOAT, G.BW[0], G.BH[0], RW);
    VkDeviceSize nb = (VkDeviceSize)G.BW[0] * G.BH[0] * 4;
    ok &= buf_make(&G.ofx, nb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    ok &= buf_make(&G.ofy, nb, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    if (!ok) {
        free_sized();
        rt_log("framegen: cannot allocate its images for %ux%u: no frame generation", w, h);
        return 0;
    }
    G.W = w, G.H = h, G.flow_div = C.flow_div;
    G.fresh = 1;
    rt_log("framegen: frame %ux%u, optical flow %ux%u .. %ux%u (%u levels, blocks %ux%u at the finest)", w, h, G.LW[0],
           G.LH[0], G.LW[NL - 1], G.LH[NL - 1], NL, G.BW[0], G.BH[0]);
    return 1;
}

static int ensure_motion(uint32_t w, uint32_t h) {
    if (G.MW == w && G.MH == h && G.motion[0].img) return 1;
    if (G.MW) vkQueueWaitIdle(vk_ctx()->queue);
    for (int k = 0; k < 2; k++) img_free(&G.motion[k]), G.motion_ok[k] = 0;
    buf_free(&G.gfx), buf_free(&G.gfy), buf_free(&G.tiles);
    G.MW = G.MH = 0;
    int ok = 1;
    for (int k = 0; k < 2; k++)
        ok &= img_make(&G.motion[k], VK_FORMAT_R16G16B16A16_SFLOAT, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    ok &= buf_make(&G.gfx, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    ok &= buf_make(&G.gfy, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0);
    ok &= buf_make(&G.tiles, (VkDeviceSize)((w + 7) / 8) * ((h + 7) / 8) * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0);
    if (!ok) {
        for (int k = 0; k < 2; k++) img_free(&G.motion[k]);
        buf_free(&G.gfx), buf_free(&G.gfy), buf_free(&G.tiles);
        return 0;
    }
    G.MW = w, G.MH = h;
    G.motion_fresh = 1;
    return 1;
}

// ---- recording helpers
static void pass(VkCommandBuffer cb, unsigned slot, int p, int shader, const Binds *bd, const FgPc *pc, uint32_t gx,
                 uint32_t gy) {
    VkDescriptorSet set = G.set[slot][p];
    VkDescriptorImageInfo ii[10];
    VkDescriptorBufferInfo bi[5];
    VkWriteDescriptorSet w[15];
    uint32_t n = 0;
    for (uint32_t i = 0; i < 6; i++)
        if (bd->s[i]) {
            ii[i] = (VkDescriptorImageInfo){G.lin, bd->s[i], VK_IMAGE_LAYOUT_GENERAL};
            w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, i, 0, 1,
                                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[i], NULL, NULL};
        }
    for (uint32_t i = 0; i < 3; i++)
        if (bd->st[i]) {
            ii[6 + i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, bd->st[i], VK_IMAGE_LAYOUT_GENERAL};
            w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 6 + i, 0, 1,
                                            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[6 + i], NULL, NULL};
        }
    for (uint32_t i = 0; i < 5; i++)
        if (bd->b[i]) {
            bi[i] = (VkDescriptorBufferInfo){bd->b[i], 0, VK_WHOLE_SIZE};
            w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 9 + i, 0, 1,
                                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[i], NULL};
        }
    if (bd->s14) {
        ii[9] = (VkDescriptorImageInfo){G.lin, bd->s14, VK_IMAGE_LAYOUT_GENERAL};
        w[n++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 14, 0, 1,
                                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[9], NULL, NULL};
    }
    vkUpdateDescriptorSets(vk_ctx()->dev, n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, G.pipe[shader]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, G.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, G.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *pc, pc);
    vkCmdDispatch(cb, gx ? gx : 1, gy ? gy : 1, 1);
}

static uint32_t div8(uint32_t v) { return (v + 7) / 8; }

// an IEEE half of a small whole number (0 .. 2047), for packHalf2x16 in a shader
static uint16_t half_of(float f) {
    uint32_t v = f > 0 ? (uint32_t)(f + 0.5f) : 0;
    if (!v) return 0;
    if (v > 2047) v = 2047;
    int e = 31 - __builtin_clz(v);   // v = 1.m * 2^e
    uint32_t m = (v << (10 - e)) & 0x3ff;
    return (uint16_t)((uint32_t)(e + 15) << 10 | m);
}

// ---- captures (framegen_pass_end, in the replay's command buffer)
int framegen_capturing(void) { return C.on && G.ok; }

static void capture_velocity(VkCommandBuffer cb, const FgImage *v, const FgImage *d, const float vp[4]) {
    VkDevice dev = vk_ctx()->dev;
    if (!G.vel.img || G.VW != v->w || G.VH != v->h) {
        if (G.vel.img) vkQueueWaitIdle(vk_ctx()->queue);
        img_free(&G.vel);
        if (!img_make(&G.vel, VK_FORMAT_R16G16_UNORM, v->w, v->h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return;
        G.VW = v->w, G.VH = v->h;
        to_general(cb, G.vel.img);
    }
    VkImageCopy ic = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
                      {v->w, v->h, 1}};
    vkCmdCopyImage(cb, v->img, VK_IMAGE_LAYOUT_GENERAL, G.vel.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    G.vel_seq = G.seq;
    // UE renders into a view rectangle of its targets (dynamic resolution: the targets can be larger); the frame
    // shows that rectangle. The pass's viewport is it; the whole target when it looks wrong.
    float r[4] = {0, 0, (float)v->w, (float)v->h};
    if (vp[2] >= 16 && vp[3] >= 16 && vp[0] >= 0 && vp[1] >= 0 && vp[0] + vp[2] <= v->w + 0.5f && vp[1] + vp[3] <= v->h + 0.5f)
        memcpy(r, vp, sizeof r);
    if (memcmp(r, G.vvp, sizeof r) && G.logged_vel)
        rt_log("framegen: the game's view rectangle in its %ux%u velocity target: %.0f,%.0f %.0fx%.0f", v->w, v->h, r[0],
               r[1], r[2], r[3]);
    memcpy(G.vvp, r, sizeof r);
    int kind = 0, bytes = 0;
    if (d->img) {
        if (d->fmt == VK_FORMAT_D32_SFLOAT || d->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) kind = 2, bytes = 4;
        else if (d->fmt == VK_FORMAT_D16_UNORM || d->fmt == VK_FORMAT_D16_UNORM_S8_UINT) kind = 4, bytes = 2;
    }
    if (kind) {
        VkDeviceSize need = (VkDeviceSize)d->w * d->h * bytes + 4;
        if (G.depth.size < need) {
            if (G.depth.buf) vkQueueWaitIdle(vk_ctx()->queue);
            buf_free(&G.depth);
            if (!buf_make(&G.depth, need, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0)) kind = 0;
        }
    }
    if (kind) {
        VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {0, 0, 0}, {d->w, d->h, 1}};
        vkCmdCopyImageToBuffer(cb, d->img, VK_IMAGE_LAYOUT_GENERAL, G.depth.buf, 1, &bic);
        G.DW = d->w, G.DH = d->h, G.dkind = kind;
        G.depth_seq = G.seq;
    }
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    (void)dev;
    if (!G.logged_vel++)
        rt_log("framegen: the game's velocity: %ux%u R16G16 UNORM target (view %.0f,%.0f %.0fx%.0f), depth %s", v->w, v->h,
               G.vvp[0], G.vvp[1], G.vvp[2], G.vvp[3],
               kind == 2 ? "32-bit float" : kind == 4 ? "16-bit" : d->img ? "in an unsupported format (none used)"
                                                                          : "not bound (none used)");
}

static int presented(VkImage img) {
    for (int i = 0; i < G.npres; i++)
        if (G.presented[i] == img) return 1;
    return 0;
}

static void capture_pre(VkCommandBuffer cb, const FgImage *t, uint32_t draws) {
    int e = -1, lru = 0;
    for (int i = 0; i < NCAP; i++) {
        if (G.cap[i].key == t->img) e = i;
        if (G.cap[i].used < G.cap[lru].used) lru = i;
    }
    if (e < 0) {   // a new window texture: take the least recently used entry
        e = lru;
        if (G.cap[e].copy.img && (G.cap[e].w != t->w || G.cap[e].h != t->h)) {
            vkQueueWaitIdle(vk_ctx()->queue);
            img_free(&G.cap[e].copy);
        }
        G.cap[e].key = t->img;
        G.cap[e].first_seq = G.cap[e].cap_seq = ~0ull;
    }
    if (!G.cap[e].copy.img) {
        if (!img_make(&G.cap[e].copy, VK_FORMAT_R8G8B8A8_UNORM, t->w, t->h,
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
            return;
        G.cap[e].w = t->w, G.cap[e].h = t->h;
        to_general(cb, G.cap[e].copy.img);
    }
    G.cap[e].used = G.seq;
    if (G.cap[e].first_seq != G.seq) {   // the first pass that drew into it in this frame: the game's picture
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)t->w, (int32_t)t->h, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)t->w, (int32_t)t->h, 1}}};
        vkCmdBlitImage(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, G.cap[e].copy.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       VK_FILTER_NEAREST);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0,
                             NULL);
        G.cap[e].first_seq = G.seq;
        G.cap[e].first_draws = draws;
        G.cap[e].later_passes = G.cap[e].later_draws = 0;
    } else {   // later passes into it: the UI
        G.cap[e].later_passes++;
        G.cap[e].later_draws += draws;
        G.cap[e].cap_seq = G.seq;   // there is a UI on top: the copy is the image before it
    }
}

void framegen_pass_end(VkCommandBuffer cb, const FgPass *p) {
    if (!C.on || !G.ok || !cb) return;
    if (p->depth.img) G.last_depth = p->depth;
    // UE's velocity: an R16G16 UNORM target of the pass's size (its clear pass has no draws: nothing moving, nothing
    // to copy; a frame without draws into it uses optical flow alone, which is the same)
    if (C.game_motion && p->ncolor >= 1 && p->color[0].img && p->color[0].fmt == VK_FORMAT_R16G16_UNORM && p->draws > 0 &&
        p->color[0].w == p->w && p->color[0].h == p->h && p->w >= 64 && p->h >= 64) {
        FgImage d = {0};
        if (p->depth.img && p->depth.w == p->w && p->depth.h == p->h) d = p->depth;
        else if (G.last_depth.img && G.last_depth.w == p->w && G.last_depth.h == p->h) d = G.last_depth;
        capture_velocity(cb, &p->color[0], &d, p->vp);
    }
    if (C.ui == UI_AUTO && p->ncolor == 1 && p->color[0].img && p->draws > 0 && presented(p->color[0].img))
        capture_pre(cb, &p->color[0], p->draws);
}

// ---- the present
int framegen_active(void) {
    config();
    return C.on;
}

int framegen_replace_real(OvSource *s) {
    if (C.debug != DBG_GENONLY || !G.last_generated) return 0;
    *s = G.last_gen;
    return 1;
}

static void stats(uint64_t now) {
    if (!G.stats_t0) {
        G.stats_t0 = now, G.stats_real0 = G.n_real, G.stats_gen0 = G.n_gen;
        return;
    }
    double dt = (now - G.stats_t0) / 1e9;
    if (dt < 10.0) return;
    G.fps_real = (G.n_real - G.stats_real0) / dt;
    G.fps_out = (G.n_real - G.stats_real0 + G.n_gen - G.stats_gen0) / dt;
    const uint32_t *sm = G.scd.map;
    uint32_t cuts = sm ? sm[3] : 0, checked = sm ? sm[16] : 0, rejected = sm ? sm[17] : 0;
    uint32_t dc = checked - G.checked0, dr = rejected - G.rejected0;
    rt_log("framegen: %.1f real -> %.1f presented fps; %llu generated, %llu skipped for gaps over %.0f ms, %u scene "
           "cuts; GPU %.2f ms per generated frame (%llu timed); game motion in %llu frames (%.0f%% of its moving texels "
           "refused: the pictures disagree), image before the UI in %llu",
           G.fps_real, G.fps_out, (unsigned long long)(G.n_gen - G.stats_gen0), (unsigned long long)G.n_gap,
           C.max_gap_ms, cuts - G.cuts0, G.n_ts ? G.ts_sum_ms / G.n_ts : 0.0, (unsigned long long)G.n_ts,
           (unsigned long long)G.n_vel, dc ? 100.0 * dr / dc : 0.0, (unsigned long long)G.n_pre);
    G.cuts0 = cuts, G.checked0 = checked, G.rejected0 = rejected;
    G.stats_t0 = now, G.stats_real0 = G.n_real, G.stats_gen0 = G.n_gen;
    G.n_gap = G.n_vel = G.n_pre = 0;
    if (G.n_ts) G.last_ms = G.ts_sum_ms / G.n_ts;
    G.ts_sum_ms = 0, G.n_ts = 0;
}

void framegen_status(char *buf, size_t n) {
    if (!n) return;
    buf[0] = 0;
    if (!C.on) return;
    if (!G.ok) snprintf(buf, n, "FG: not available");
    else snprintf(buf, n, "FG 2x: %.1f -> %.1f fps, GPU %.1f ms", G.fps_real, G.fps_out, G.last_ms);
}

// ---- analysis dumps (FF_FRAMEGEN_DUMP=<dir>, FF_FRAMEGEN_DUMP_AT=n,n,...: present numbers, counted from 1 as the
// Linux virtual window names its files): the frame's RGBA8 copy, the image before the UI, the velocity target (raw
// R16G16), its depth (raw 32-bit) and the motion (RGBA16F) as raw files <dir>/fg_<n>_{col,pre,vel,depth,motion}.raw,
// with a line in the log giving sizes and the view rectangle. Waits for the GPU: for tests only.
static struct {
    int init, n;
    char dir[256];
    uint64_t at[64];
    Buf buf;
    int pending;
    uint64_t pend_n;
    size_t off[5], len[5];
} DD;

static int dump_wanted(uint64_t n) {
    if (!DD.init) {
        DD.init = 1;
        const char *d = plat_getenv("FF_FRAMEGEN_DUMP"), *a = plat_getenv("FF_FRAMEGEN_DUMP_AT");
        if (d && *d && a) {
            snprintf(DD.dir, sizeof DD.dir, "%s", d);
            plat_mkdir_p(DD.dir);
            for (const char *p = a; *p && DD.n < 64;) {
                char *e;
                unsigned long long v = strtoull(p, &e, 10);
                if (e == p) break;
                DD.at[DD.n++] = v;
                p = *e ? e + 1 : e;
            }
        }
    }
    for (int i = 0; i < DD.n; i++)
        if (DD.at[i] == n) return 1;
    return 0;
}

static void dump_finish(void) {
    if (!DD.pending) return;
    DD.pending = 0;
    vkQueueWaitIdle(vk_ctx()->queue);
    static const char *const nm[5] = {"col", "pre", "vel", "depth", "motion"};
    for (int k = 0; k < 5; k++) {
        if (!DD.len[k]) continue;
        char path[400];
        snprintf(path, sizeof path, "%s/fg_%05llu_%s.raw", DD.dir, (unsigned long long)DD.pend_n, nm[k]);
        FILE *f = fopen(path, "wb");
        if (f) fwrite((uint8_t *)DD.buf.map + DD.off[k], 1, DD.len[k], f), fclose(f);
    }
}

static void dump_record(VkCommandBuffer cb, uint64_t n, int cur, int pre_ok, int vel_ok, int dk) {
    size_t sz[5] = {(size_t)G.W * G.H * 4, pre_ok ? (size_t)G.W * G.H * 4 : 0, vel_ok ? (size_t)G.VW * G.VH * 4 : 0,
                    dk ? (size_t)G.DW * G.DH * (dk == 2 ? 4 : 2) : 0, vel_ok ? (size_t)G.MW * G.MH * 8 : 0};
    size_t total = 0;
    for (int k = 0; k < 5; k++) DD.off[k] = total, DD.len[k] = sz[k], total += (sz[k] + 255) & ~(size_t)255;
    if (DD.buf.size < total) {
        vkQueueWaitIdle(vk_ctx()->queue);
        buf_free(&DD.buf);
        if (!buf_make(&DD.buf, total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1) || !DD.buf.map) return;
    }
    VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {G.W, G.H, 1}};
    bic.bufferOffset = DD.off[0];
    vkCmdCopyImageToBuffer(cb, G.col[cur].img, VK_IMAGE_LAYOUT_GENERAL, DD.buf.buf, 1, &bic);
    if (sz[1]) bic.bufferOffset = DD.off[1], vkCmdCopyImageToBuffer(cb, G.pre[cur].img, VK_IMAGE_LAYOUT_GENERAL, DD.buf.buf, 1, &bic);
    if (sz[2]) {
        bic.bufferOffset = DD.off[2], bic.imageExtent = (VkExtent3D){G.VW, G.VH, 1};
        vkCmdCopyImageToBuffer(cb, G.vel.img, VK_IMAGE_LAYOUT_GENERAL, DD.buf.buf, 1, &bic);
    }
    if (sz[3]) {
        VkBufferCopy bc = {0, DD.off[3], sz[3]};
        vkCmdCopyBuffer(cb, G.depth.buf, DD.buf.buf, 1, &bc);
    }
    if (sz[4]) {
        bic.bufferOffset = DD.off[4], bic.imageExtent = (VkExtent3D){G.MW, G.MH, 1};
        vkCmdCopyImageToBuffer(cb, G.motion[cur].img, VK_IMAGE_LAYOUT_GENERAL, DD.buf.buf, 1, &bic);
    }
    DD.pending = 1, DD.pend_n = n;
    rt_log("framegen: dump of present %llu: frame %ux%u, velocity %ux%u (view %.0f,%.0f %.0fx%.0f), depth %ux%u kind %d, "
           "image before the UI %d -> %s", (unsigned long long)n, G.W, G.H, G.VW, G.VH, G.vvp[0], G.vvp[1], G.vvp[2],
           G.vvp[3], G.DW, G.DH, dk, pre_ok, DD.dir);
}

int framegen_record(VkCommandBuffer cb, unsigned slot, const OvSource *s, OvSource *out) {
    VkCtx *c = vk_ctx();
    uint64_t seq = G.seq++;   // the frame being presented: its captures carry seq
    dump_finish();
    G.last_depth = (FgImage){0};
    G.last_generated = 0;
    if (!c || !cb) return 0;
    config();
    // the window textures the game presents (the pre-UI capture watches passes into them)
    if (!presented(s->img)) {
        memmove(G.presented + 1, G.presented, sizeof G.presented - sizeof *G.presented);
        G.presented[0] = s->img;
        if (G.npres < NPRES) G.npres++;
    }
    if (!C.on) {
        G.have_prev = 0;
        return 0;
    }
    if (!G.tried) init();
    if (!G.ok) return 0;
    slot %= FG_SLOTS;
    uint64_t now = plat_now_ns();
    double gap_ms = G.last_real_ns ? (now - G.last_real_ns) / 1e6 : 1e9;
    G.last_real_ns = now;
    G.n_real++;
    stats(now);
    // the GPU time of this slot's last generated frame (its submission finished)
    if (G.ts_ok && G.ts_pending[slot]) {
        uint64_t t[2];
        if (vkGetQueryPoolResults(c->dev, G.qp, slot * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double ms = (double)((t[1] - t[0]) & G.ts_mask) * G.ts_period_ns / 1e6;
            if (ms >= 0 && ms < 1000) G.ts_sum_ms += ms, G.n_ts++;
        }
        G.ts_pending[slot] = 0;
    }
    uint32_t W = s->w, H = s->h;
    if (W < 64 || H < 64 || !ensure_size(W, H)) return 0;
    int vel_ok = C.game_motion && G.vel.img && G.vel_seq == seq;
    if (vel_ok && !ensure_motion(G.VW, G.VH)) vel_ok = 0;
    const VkPipelineStageFlags ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, XF = VK_PIPELINE_STAGE_TRANSFER_BIT,
                               CS = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    // the game's work (earlier submissions) and the last frame's reads of our images before this
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, ALL, XF | CS, 0, 1, &mb, 0, NULL, 0, NULL);
    if (G.fresh) {
        G.fresh = 0;
        for (int k = 0; k < 2; k++) {
            to_general(cb, G.col[k].img), to_general(cb, G.pre[k].img);
            for (int l = 0; l < NL; l++) to_general(cb, G.luma[k][l].img);
        }
        for (int l = 0; l < NL; l++) to_general(cb, G.flow[l].img), to_general(cb, G.pred[l].img);
        to_general(cb, G.flowf.img), to_general(cb, G.gen.img), to_general(cb, G.dummy.img);
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, G.dummy.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rr);
        vkCmdFillBuffer(cb, G.hist.buf, 0, VK_WHOLE_SIZE, 0);
    }
    if (G.motion_fresh) {
        G.motion_fresh = 0;
        for (int k = 0; k < 2; k++) to_general(cb, G.motion[k].img);
    }
    if (G.ts_ok) {
        vkCmdResetQueryPool(cb, G.qp, slot * 2, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, G.qp, slot * 2);
    }
    int cur = G.cur ^ 1, prev = G.cur;
    // 1. B: the final image, the image before the UI, the motion
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)W, (int32_t)H, 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)W, (int32_t)H, 1}}};
    vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, G.col[cur].img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    int pre_ok = 0;
    if (C.ui == UI_AUTO)
        for (int i = 0; i < NCAP; i++)
            if (G.cap[i].key == s->img && G.cap[i].cap_seq == seq && G.cap[i].w == W && G.cap[i].h == H && G.cap[i].copy.img) {
                VkImageCopy ic = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                  {0, 0, 0}, {W, H, 1}};
                vkCmdCopyImage(cb, G.cap[i].copy.img, VK_IMAGE_LAYOUT_GENERAL, G.pre[cur].img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
                pre_ok = 1;
                if (G.logged_pre < 3 || G.n_real % 600 == 0) {
                    G.logged_pre++;
                    rt_log("framegen: frame %llu: the image before the UI after a pass of %u draws; %u later passes with %u "
                           "draws (the UI)", (unsigned long long)seq, G.cap[i].first_draws, G.cap[i].later_passes,
                           G.cap[i].later_draws);
                }
            }
    G.n_pre += pre_ok;
    bar(cb);
    FgPc pc;
    Binds bd;
    if (vel_ok) {
        memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
        int dk = G.depth.buf && G.depth_seq == seq ? G.dkind : 0;
        pc.a[0] = (int32_t)G.MW, pc.a[1] = (int32_t)G.MH, pc.a[2] = (int32_t)(dk ? G.DW : 1), pc.a[3] = (int32_t)(dk ? G.DH : 1);
        pc.b[0] = 1 | dk, pc.b[1] = (int32_t)(dk ? G.DW : 1);
        pc.f[0] = (float)W, pc.f[1] = (float)H, pc.f[2] = 32767.f / 65535.f, pc.f[3] = 1.f / (0.499f * 0.5f);
        memcpy(pc.g, G.vvp, sizeof pc.g);
        bd.s[0] = G.vel.view, bd.st[0] = G.motion[cur].view, bd.b[0] = dk ? G.depth.buf : G.scd.buf;
        // the check of the vectors against the pictures (A's and B's, before the UI when both have one)
        int both_pre = pre_ok && G.pre_ok[prev];
        bd.s[1] = G.have_prev ? (both_pre ? G.pre[prev].view : G.col[prev].view) : G.col[cur].view;
        bd.s[2] = both_pre ? G.pre[cur].view : G.col[cur].view;
        bd.s[3] = G.motion_ok[prev] ? G.motion[prev].view : G.dummy.view;
        bd.b[2] = G.tiles.buf;
        int check = G.have_prev && C.check_motion;
        if (check) pc.b[0] |= 8 | (G.motion_ok[prev] ? 16 : 0);
        pass(cb, slot, P_PREP, S_PREP, &bd, &pc, div8(G.MW), div8(G.MH));
        if (check) {   // per object: refuse the vectors the pictures disagree with
            bar(cb);
            memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
            pc.a[0] = (int32_t)G.MW, pc.a[1] = (int32_t)G.MH, pc.a[2] = (int32_t)div8(G.MW), pc.a[3] = (int32_t)div8(G.MH);
            bd.st[0] = G.motion[cur].view, bd.b[1] = G.scd.buf, bd.b[2] = G.tiles.buf;
            pass(cb, slot, P_CHECK, S_CHECK, &bd, &pc, div8(G.MW), div8(G.MH));
        }
        G.n_vel++;
    }
    G.motion_ok[cur] = vel_ok;
    if (vel_ok) memcpy(G.mvp, G.vvp, sizeof G.mvp);   // (A's is taken to be the same: one mapping for both)
    // 2. luma pyramid and scene change
    memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
    pc.a[0] = (int32_t)G.LW[0], pc.a[1] = (int32_t)G.LH[0], pc.a[2] = C.flow_div >= 4 ? 2 : 1;
    bd.s[0] = pre_ok ? G.pre[cur].view : G.col[cur].view, bd.st[0] = G.luma[cur][0].view;
    pass(cb, slot, P_LUMA, S_LUMA, &bd, &pc, div8(G.LW[0]), div8(G.LH[0]));
    for (int l = 1; l < NL; l++) {
        bar(cb);
        memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
        pc.a[0] = (int32_t)G.LW[l], pc.a[1] = (int32_t)G.LH[l];
        bd.s[0] = G.luma[cur][l - 1].view, bd.st[0] = G.luma[cur][l].view;
        pass(cb, slot, P_DOWN + l - 1, S_DOWN, &bd, &pc, div8(G.LW[l]), div8(G.LH[l]));
    }
    bar(cb);
    int first = !G.have_prev;
    memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
    pc.a[0] = first ? 16 : 0;
    bd.s[0] = G.luma[cur][NL >= 3 ? 2 : NL - 1].view, bd.b[0] = G.scd.buf, bd.b[1] = G.hist.buf;
    pass(cb, slot, P_SCD, S_SCD, &bd, &pc, 3, 3);
    bar(cb);
    memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
    pc.a[0] = first ? 16 : 0;
    pc.f[0] = 0.48f;
    bd.b[0] = G.scd.buf;
    pass(cb, slot, P_SCDF, S_SCDF, &bd, &pc, 1, 1);
    bar(cb);
    // 3. the generated frame
    int gen = G.have_prev && gap_ms <= C.max_gap_ms;
    if (G.have_prev && !gen) G.n_gap++;
    if (gen) {
        // optical flow, B -> A, coarsest level first
        for (int l = NL - 1; l >= 0; l--) {
            memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
            pc.a[0] = (int32_t)G.BW[l], pc.a[1] = (int32_t)G.BH[l], pc.a[2] = l, pc.a[3] = NL;
            bd.s[0] = G.luma[cur][l].view, bd.s[1] = G.luma[prev][l].view;
            bd.s[2] = l == NL - 1 ? G.dummy.view : G.pred[l].view;
            bd.st[0] = G.flow[l].view, bd.b[0] = G.scd.buf;
            pass(cb, slot, P_SEARCH + (NL - 1 - l), S_SEARCH, &bd, &pc, G.BW[l], G.BH[l]);
            bar(cb);
            if (l > 0) {
                memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
                pc.a[0] = (int32_t)G.BW[l - 1], pc.a[1] = (int32_t)G.BH[l - 1];
                bd.s[0] = G.luma[cur][l].view, bd.s[1] = G.luma[prev][l].view, bd.s[2] = G.flow[l].view;
                bd.st[0] = G.pred[l - 1].view, bd.b[0] = G.scd.buf;
                pass(cb, slot, P_SCALE + (NL - 1 - l), S_SCALE, &bd, &pc, (G.BW[l - 1] + 3) / 4, (G.BH[l - 1] + 3) / 4);
                bar(cb);
            }
        }
        memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
        pc.a[0] = (int32_t)G.BW[0], pc.a[1] = (int32_t)G.BH[0];
        bd.s[0] = G.flow[0].view, bd.st[0] = G.flowf.view;
        pass(cb, slot, P_FILTER, S_FILTER, &bd, &pc, div8(G.BW[0]), div8(G.BH[0]));
        // the vector fields at t = 1/2
        vkCmdFillBuffer(cb, G.ofx.buf, 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cb, G.ofy.buf, 0, VK_WHOLE_SIZE, 0);
        int game_b = G.motion_ok[cur], game_a = G.motion_ok[prev] && G.MW;
        if (game_b) {
            vkCmdFillBuffer(cb, G.gfx.buf, 0, VK_WHOLE_SIZE, 0);
            vkCmdFillBuffer(cb, G.gfy.buf, 0, VK_WHOLE_SIZE, 0);
        }
        bar(cb);
        const float t = 0.5f;
        if (game_b) {
            memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
            pc.a[0] = (int32_t)G.MW, pc.a[1] = (int32_t)G.MH;
            pc.f[0] = 1.f - t, pc.f[1] = G.mvp[2] / W, pc.f[2] = G.mvp[3] / H;
            bd.s[0] = G.motion[cur].view, bd.b[0] = G.gfx.buf, bd.b[1] = G.gfy.buf;
            pass(cb, slot, P_GSCAT, S_GSCAT, &bd, &pc, div8(G.MW), div8(G.MH));
        }
        memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
        pc.a[0] = (int32_t)G.BW[0], pc.a[1] = (int32_t)G.BH[0];
        pc.f[0] = 1.f - t;
        bd.s[0] = G.flowf.view, bd.b[0] = G.ofx.buf, bd.b[1] = G.ofy.buf;
        pass(cb, slot, P_OSCAT, S_OSCAT, &bd, &pc, div8(G.BW[0]), div8(G.BH[0]));
        bar(cb);
        // the frame
        int use_pre = pre_ok && G.pre_ok[prev];
        memset(&pc, 0, sizeof pc), memset(&bd, 0, sizeof bd);
        pc.a[0] = (int32_t)W, pc.a[1] = (int32_t)H;
        pc.a[2] = (int32_t)(G.MW ? G.MW : 1), pc.a[3] = (int32_t)(G.MH ? G.MH : 1);
        pc.b[0] = (int32_t)G.BW[0], pc.b[1] = (int32_t)G.BH[0];
        pc.b[2] = (game_a ? 1 : 0) | (game_b ? 2 : 0) | (use_pre ? 4 : 0) | (!use_pre && C.ui != UI_NONE ? 8 : 0) | 16;
        pc.b[3] = C.debug == DBG_VECTORS ? 1 : C.debug == DBG_UI ? 2 : C.debug == DBG_FLOW ? 3 : C.debug == DBG_RULES ? 4 : 0;
        pc.f[0] = t;
        pc.f[1] = G.MW ? G.mvp[2] / W : 1.f, pc.f[2] = G.MH ? G.mvp[3] / H : 1.f;
        uint32_t org = G.MW ? (uint32_t)half_of(G.mvp[0]) | (uint32_t)half_of(G.mvp[1]) << 16 : 0;
        memcpy(&pc.f[3], &org, 4);   // (the shader reads it as bits: unpackHalf2x16)
        pc.g[0] = (float)W / G.LW[0], pc.g[1] = (float)H / G.LH[0];
        pc.g[2] = 2.5f / 255.f, pc.g[3] = 0.25f;
        bd.s[0] = use_pre ? G.pre[prev].view : G.col[prev].view;
        bd.s[1] = use_pre ? G.pre[cur].view : G.col[cur].view;
        bd.s[2] = G.col[cur].view;
        bd.s[3] = game_a ? G.motion[prev].view : G.dummy.view;
        bd.s[4] = game_b ? G.motion[cur].view : G.dummy.view;
        bd.s[5] = G.flowf.view;
        bd.s14 = G.col[prev].view;   // A's final image (the UI's translucency, with use_pre)
        bd.st[0] = G.gen.view;
        bd.b[0] = game_b ? G.gfx.buf : G.ofx.buf, bd.b[1] = game_b ? G.gfy.buf : G.ofy.buf;
        bd.b[2] = G.ofx.buf, bd.b[3] = G.ofy.buf, bd.b[4] = G.scd.buf;
        pass(cb, slot, P_RESOLVE, S_RESOLVE, &bd, &pc, div8(W), div8(H));
        // the composition (overlay.c) reads it next
        ov_barrier(cb, G.gen.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_SHADER_WRITE_BIT, XF | CS,
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
        if (G.ts_ok) {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, G.qp, slot * 2 + 1);
            G.ts_pending[slot] = 1;
        }
        *out = (OvSource){G.gen.img, VK_FORMAT_R8G8B8A8_UNORM, W, H, {s->crop[0], s->crop[1], s->crop[2], s->crop[3]}};
        G.last_gen = *out;
        G.last_generated = 1;
        G.n_gen++;
        if (!G.logged_gen++)
            rt_log("framegen: first generated frame %ux%u (game motion: A %d, B %d; image before the UI: %d)", W, H, game_a,
                   game_b, use_pre);
    } else if (G.ts_ok) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, G.qp, slot * 2 + 1);   // (unused: kept paired)
    }
    if (dump_wanted(seq + 1)) {
        bar(cb);
        dump_record(cb, seq + 1, cur, pre_ok, vel_ok, G.depth.buf && G.depth_seq == seq ? G.dkind : 0);
    }
    G.pre_ok[cur] = pre_ok;
    G.cur = cur;
    G.have_prev = 1;
    return gen;
}
