// AMD FidelityFX Super Resolution 1 on the present path (overlay.h fsr1_record), after TotK Recomp's runtime/vk_fsr.c:
//   EASU (shaders/fsr_easu.comp) scales the game's crop rectangle to the window size when it is smaller; RCAS
//   (shaders/fsr_rcas.comp) sharpens the EASU result, or the game's image itself at 1:1. Both are compute passes over
//   the window size into RGBA8 storage images of their own (the PS4's swapchain images are linear and not storage
//   capable); overlay.c then blits the result 1:1 into the window image.
// The shaders are AMD's ffx_a.h / ffx_fsr1.h (MIT, shaders/ffx/LICENSE.txt), FP32 only (GFX7 has no float16), and
// compute AMD's constants from the push constants. Descriptor sets: two per slot, rewritten when the slot records
// again (the caller waited for its previous use). Cost at 1080p: two passes of ~2 M pixels and a copy per present.
#include <stdint.h>
#include <string.h>

#include "host.h"
#include "overlay.h"

#include "fsr_easu_comp_spv.h"
#include "fsr_rcas_comp_spv.h"

static struct {
    int tried, ok;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline easu, rcas;
    VkSampler sampler;
    VkDescriptorPool pool;
    VkDescriptorSet set[OV_SLOTS][2];
    VkImage img[2];   // EASU output, RCAS output
    VkDeviceMemory mem[2];
    VkImageView view[2];
    uint32_t w, h;
    int logged;
} F;

static VkPipeline make_pipeline(VkDevice dev, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL};
    ci.layout = F.layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(dev, m, NULL);
    return p;
}

static int init(VkDevice dev) {
    F.tried = 1;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        rt_log("overlay: FSR 1 off: no RGBA8 storage images; the present scales bilinearly");
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, OV_SLOTS * 2},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, OV_SLOTS * 2}};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, OV_SLOTS * 2, 2, ps};
    if (vkCreateDescriptorSetLayout(dev, &dci, NULL, &F.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &F.dsl, 1, &pr};
    if (vkCreatePipelineLayout(dev, &li, NULL, &F.layout) != VK_SUCCESS ||
        vkCreateSampler(dev, &si, NULL, &F.sampler) != VK_SUCCESS ||
        vkCreateDescriptorPool(dev, &pci, NULL, &F.pool) != VK_SUCCESS)
        goto fail;
    VkDescriptorSetLayout dsls[OV_SLOTS * 2];
    for (int i = 0; i < OV_SLOTS * 2; i++) dsls[i] = F.dsl;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, F.pool, OV_SLOTS * 2, dsls};
    if (vkAllocateDescriptorSets(dev, &ai, &F.set[0][0]) != VK_SUCCESS) goto fail;
    if (!(F.easu = make_pipeline(dev, fsr_easu_comp_spv, sizeof fsr_easu_comp_spv)) ||
        !(F.rcas = make_pipeline(dev, fsr_rcas_comp_spv, sizeof fsr_rcas_comp_spv)))
        goto fail;
    rt_log("overlay: FSR 1 (EASU + RCAS, FP32) ready for the present");
    return F.ok = 1;
fail:
    rt_log("overlay: FSR 1 off: its pipelines could not be created; the present scales bilinearly");
    return 0;
}

static int ensure_images(uint32_t w, uint32_t h) {
    if (F.img[0] && F.w == w && F.h == h) return 1;
    if (F.img[0]) {   // a window size change: earlier presents may still read them
        vkQueueWaitIdle(vk_ctx()->queue);
        for (int i = 0; i < 2; i++) ov_image_free(&F.img[i], &F.mem[i], &F.view[i]);
    }
    for (int i = 0; i < 2; i++)
        if (!ov_image(VK_FORMAT_R8G8B8A8_UNORM, w, h,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &F.img[i],
                      &F.mem[i], &F.view[i])) {
            for (int k = 0; k < 2; k++) ov_image_free(&F.img[k], &F.mem[k], &F.view[k]);
            return 0;
        }
    F.w = w, F.h = h;
    return 1;
}

static void bind_pass(VkCommandBuffer cb, VkDescriptorSet set, VkPipeline p, VkImageView in, VkImageView out,
                      const float pc[8]) {
    VkDescriptorImageInfo ii = {F.sampler, in, VK_IMAGE_LAYOUT_GENERAL}, oi = {VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, NULL, NULL},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &oi, NULL, NULL}};
    vkUpdateDescriptorSets(vk_ctx()->dev, 2, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
}

int fsr1_record(VkCommandBuffer cb, unsigned slot, VkImageView src_view, uint32_t sw, uint32_t sh, const int crop[4],
                uint32_t w, uint32_t h, float sharp, VkImage *out) {
    VkCtx *c = vk_ctx();
    if (!c || !src_view) return 0;
    if (!F.tried) init(c->dev);
    int cw = crop[2], ch = crop[3];
    int scale = (uint32_t)cw != w || (uint32_t)ch != h;
    if (!F.ok || (scale && ((uint32_t)cw > w || (uint32_t)ch > h)) || (!scale && sharp < 0)) return 0;   // (no downscale)
    if (!ensure_images(w, h)) return 0;
    slot %= OV_SLOTS;
    if (!F.logged || F.logged != (scale ? 1 : 2) + (sharp >= 0 ? 2 : 0)) {
        F.logged = (scale ? 1 : 2) + (sharp >= 0 ? 2 : 0);
        rt_log("overlay: FSR 1: %s%dx%d -> %ux%u%s", scale ? "EASU " : "", cw, ch, w, h,
               sharp >= 0 ? (scale ? " + RCAS" : " RCAS only") : "");
    }
    const VkPipelineStageFlags CS = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, XF = VK_PIPELINE_STAGE_TRANSFER_BIT;
    // the earlier frame's copies out of the intermediates finish before this frame writes them
    for (int i = 0; i < 2; i++)
        ov_barrier(cb, F.img[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, CS | XF, 0, CS,
                   VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
    uint32_t gx = (w + 15) / 16, gy = (h + 15) / 16;
    int last = -1;
    if (scale) {
        float easu[8] = {(float)cw, (float)ch, (float)sw, (float)sh, (float)w, (float)h, (float)crop[0], (float)crop[1]};
        bind_pass(cb, F.set[slot][0], F.easu, src_view, F.view[0], easu);
        vkCmdDispatch(cb, gx, gy, 1);
        last = 0;
    }
    if (sharp >= 0) {
        if (last == 0)
            ov_barrier(cb, F.img[0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_SHADER_WRITE_BIT, CS,
                       VK_ACCESS_SHADER_READ_BIT);
        // reads: the EASU image, or the crop rectangle of the game's image (1:1), clamped to it
        int ox = last == 0 ? 0 : crop[0], oy = last == 0 ? 0 : crop[1];
        float rcas[8] = {(float)w, (float)h, sharp, 0, (float)ox, (float)oy, (float)(ox + (int)w - 1),
                         (float)(oy + (int)h - 1)};
        bind_pass(cb, F.set[slot][1], F.rcas, last == 0 ? F.view[0] : src_view, F.view[1], rcas);
        vkCmdDispatch(cb, gx, gy, 1);
        last = 1;
    }
    ov_barrier(cb, F.img[last], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_SHADER_WRITE_BIT, XF,
               VK_ACCESS_TRANSFER_READ_BIT);
    *out = F.img[last];
    return 1;
}
