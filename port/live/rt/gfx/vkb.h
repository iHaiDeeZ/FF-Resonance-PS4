// The Vulkan context of the FF Resonance graphics back end (vk_backend.c): vkGetInstanceProcAddr from gfx_platform.h
// (dlopen of libvulkan.so.1 on Linux, the statically linked RADV of ps4-kit on the PS4), the device-level entry points
// in one table, and the small context the ported TotK format table (vk_formats.c) asks for. Vulkan use stays inside
// what the PS4's RADV (GFX7) offers: Vulkan 1.3 core (dynamic rendering, synchronization2 not required), ASTC only
// when the device reports it (RADV's emulation), no D24, no uint8 indices, no conditional rendering, no host-memory
// import (VK_EXT_external_memory_host is advertised there but fails); VK_EXT_map_memory_placed when present (placed
// pools, vk_backend.c); push constants within 128 bytes.
#pragma once
#include <stdint.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "vulkan/vulkan_core.h"

#define VKB_INSTANCE_FNS(X)                                                                                          \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                               \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties)                                \
    X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceFeatures2) X(vkCreateDevice) X(vkGetDeviceProcAddr)   \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceProperties2)
#define VKB_DEVICE_FNS(X)                                                                                            \
    X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer)                    \
    X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences)                \
    X(vkResetFences) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory)        \
    X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateImage) X(vkDestroyImage)                           \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)                   \
    X(vkCreateShaderModule) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) X(vkCmdPipelineBarrier)            \
    X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdClearColorImage)   \
    X(vkCmdClearDepthStencilImage) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdClearAttachments)              \
    X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdPushConstants) X(vkCmdBindVertexBuffers2)      \
    X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdSetPrimitiveTopology) X(vkDeviceWaitIdle)         \
    X(vkQueueWaitIdle) X(vkCmdFillBuffer) X(vkCmdCopyBuffer) X(vkUnmapMemory)                                        \
    /* real shaders (vk_backend.c "game shaders"): descriptors, compute, samplers, Vulkan 1.3 dynamic state */          \
    X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets)     \
    X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCreateComputePipelines) X(vkCmdDispatch)                 \
    X(vkCmdDispatchIndirect)                                                                                         \
    X(vkCreateSampler) X(vkCreateBufferView) X(vkDestroyBufferView) X(vkDestroyShaderModule) X(vkDestroyPipeline)      \
    X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable)                   \
    X(vkCmdSetDepthCompareOp) X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp)      \
    X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias)        \
    X(vkCmdSetDepthBiasEnable) X(vkCmdSetBlendConstants) X(vkCmdSetRasterizerDiscardEnable)                           \
    X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetDepthBounds)                                                          \
    /* SAMPLES_PASSED counters (occlusion queries) */                                                                 \
    X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkGetQueryPoolResults)      \
    /* GPU time per submission (perf_stats.c) */                                                                     \
    X(vkCmdWriteTimestamp)

#define VKB_DECL(n) extern PFN_##n n;
VKB_INSTANCE_FNS(VKB_DECL)
VKB_DEVICE_FNS(VKB_DECL)
#undef VKB_DECL

typedef struct VkCtx {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;
    VkPhysicalDeviceFeatures feat;   // the core features enabled at device creation (every supported one)
    uint32_t subgroup;               // subgroupSize
} VkCtx;
VkCtx *vk_ctx(void);   // NULL before the device is up (vk_backend.c)
// vkGetPhysicalDeviceFormatProperties of the device, asked once per format (vk_backend.c; zeros before the device)
VkFormatProperties vk_format_props(VkFormat f);
