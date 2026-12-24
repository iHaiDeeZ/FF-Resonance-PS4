// FF Resonance vkprobe: Vulkan (ps4-kit's Mesa RADV, statically linked) on the PS4 GPU, presented on VideoOut
// through ps4-kit's WSI. Logs what the NVN->Vulkan front end (TotK Recomp's runtime/vk_*) will need from the
// driver, then clears and presents 120 frames at 1920x1080 and times them.
//
// Log: /data/FFRV00001-vkprobe.log, one fflush per line. Every step is logged before it runs; a watchdog thread
// logs a step that runs too long and ends the app if it never finishes. The kit's crash.log and boot-trace.log
// (RADV's own "radv/ps4:" lines and the WSI's step trace) go to /data/FFRV00001/.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "ps4_kit.h"
#include "ps4_kit_diag.h"
#include "ps4_vk_wsi.h"

#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef VKPROBE_VERSION
#define VKPROBE_VERSION "01.00"
#endif
#define LOG_PATH "/data/FFRV00001-vkprobe.log"

PS4_DIAG_DATA_DIR("/data/FFRV00001");

extern "C" {
int sceKernelDebugOutText(int channel, const char* text);
int sceKernelReserveVirtualRange(void** addr, size_t len, int flags, size_t align);
int sceKernelMunmap(void* addr, size_t len);
void* memalign(size_t align, size_t size);
// RADV's ICD entry point (statically linked; the WSI wraps it for everything else).
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);
}

namespace {

// ---- log --------------------------------------------------------------------------------------------------------

pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
FILE* g_log = nullptr;

uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
uint64_t g_t0;

void emit(const char* line) {
    char buf[1100];
    snprintf(buf, sizeof buf, "[%8.3f] %s\n", (now_ns() - g_t0) / 1e9, line);
    pthread_mutex_lock(&g_log_lock);
    if (!g_log) g_log = fopen(LOG_PATH, "w");
    if (g_log) {
        fputs(buf, g_log);
        fflush(g_log);
    }
    pthread_mutex_unlock(&g_log_lock);
    char klog[1120];
    snprintf(klog, sizeof klog, "[vkprobe] %s", buf);
    sceKernelDebugOutText(0, klog);
}

__attribute__((format(printf, 1, 2))) void plog(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    emit(line);
}

void wsi_log(const char* line) { plog("  [wsi] %s", line); }

// ---- watchdog ---------------------------------------------------------------------------------------------------

std::atomic<const char*> g_step{"start"};
std::atomic<uint64_t> g_step_ns{0};
std::atomic<int> g_step_limit_s{20};
std::atomic<bool> g_finished{false};
constexpr int kTotalLimitS = 300;  // the whole run
constexpr int kGraceS = 20;        // after a step's warning, before the app is ended

void step(const char* name, int limit_s = 20) {
    plog("step: %s", name);
    g_step_limit_s.store(limit_s);
    g_step_ns.store(now_ns());
    g_step.store(name);
}

void* watchdog(void*) {
    const char* warned = nullptr;
    for (;;) {
        usleep(250000);
        if (g_finished.load()) return nullptr;
        const char* s = g_step.load();
        const uint64_t t = now_ns();
        const double in_step = (t - g_step_ns.load()) / 1e9;
        const double total = (t - g_t0) / 1e9;
        const int limit = g_step_limit_s.load();
        if (in_step > limit && warned != s) {
            warned = s;
            ps4kit::FlipInfo fi;
            ps4kit::flip_info(&fi);
            plog("WATCHDOG: step '%s' still running after %.1f s (limit %d s); flips submitted %llu shown %lld "
                 "gpu_pending %d pending %d", s, in_step, limit, (unsigned long long)fi.submitted, (long long)fi.shown,
                 fi.gpu_pending, fi.pending);
        }
        if (in_step > limit + kGraceS || total > kTotalLimitS) {
            plog("WATCHDOG: giving up in step '%s' (%.1f s in step, %.1f s total); vkprobe " VKPROBE_VERSION
                 " ABORTED", s, in_step, total);
            ps4_kit_exit(3);
        }
    }
}

// ---- Vulkan entry points ----------------------------------------------------------------------------------------

PFN_vkGetInstanceProcAddr gipa;

#define VK_GLOBAL_FNS(X) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceVersion) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X)                                                                                       \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                          \
    X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceMemoryProperties)     \
    X(vkGetPhysicalDeviceMemoryProperties2) X(vkGetPhysicalDeviceQueueFamilyProperties)                          \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice)             \
    X(vkGetDeviceProcAddr) X(vkCreateHeadlessSurfaceEXT) X(vkGetPhysicalDeviceSurfaceFormatsKHR)                 \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)                    \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)
#define VK_DEVICE_FNS(X)                                                                                         \
    X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR)              \
    X(vkQueuePresentKHR) X(vkCreateImageView) X(vkCreateRenderPass) X(vkCreateFramebuffer)                       \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkBeginCommandBuffer)             \
    X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkQueueSubmit) X(vkCreateFence)        \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDeviceWaitIdle) X(vkAllocateMemory)             \
    X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateQueryPool) X(vkCmdResetQueryPool)                  \
    X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkCmdPipelineBarrier) X(vkCreateBuffer)                    \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCmdFillBuffer) X(vkDestroyBuffer)
#define DECLARE(fn) PFN_##fn fn;
VK_GLOBAL_FNS(DECLARE)
VK_INSTANCE_FNS(DECLARE)
VK_DEVICE_FNS(DECLARE)
#undef DECLARE
// Optional (extension or 1.3 core entry points), null when the driver has none.
PFN_vkCmdBeginRendering pvkCmdBeginRendering;
PFN_vkCmdEndRendering pvkCmdEndRendering;
PFN_vkCmdPipelineBarrier2 pvkCmdPipelineBarrier2;
PFN_vkGetMemoryHostPointerPropertiesEXT pvkGetMemoryHostPointerPropertiesEXT;
PFN_vkMapMemory2KHR pvkMapMemory2KHR;
PFN_vkUnmapMemory2KHR pvkUnmapMemory2KHR;

VkInstance instance;
VkPhysicalDevice physical;
VkDevice device;
VkQueue queue;
uint32_t queue_family;
VkPhysicalDeviceProperties props;
VkPhysicalDeviceMemoryProperties mem_props;
std::vector<VkExtensionProperties> dev_exts;
uint32_t api_version;

bool has_dev_ext(const char* name) {
    for (const VkExtensionProperties& e : dev_exts)
        if (!strcmp(e.extensionName, name)) return true;
    return false;
}

const char* yn(VkBool32 b) { return b ? "yes" : "no"; }

// ---- capabilities -----------------------------------------------------------------------------------------------

bool create_instance() {
    step("vkEnumerateInstanceVersion");
    uint32_t iv = 0;
    VkResult r = vkEnumerateInstanceVersion ? vkEnumerateInstanceVersion(&iv) : VK_ERROR_INITIALIZATION_FAILED;
    plog("instance version: %u.%u.%u (result %d)", VK_API_VERSION_MAJOR(iv), VK_API_VERSION_MINOR(iv),
         VK_API_VERSION_PATCH(iv), int(r));

    step("vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0;
    r = vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    if (n) r = vkEnumerateInstanceExtensionProperties(nullptr, &n, exts.data());
    plog("instance extensions: %u (result %d)", n, int(r));
    for (uint32_t i = 0; i < n; i++) plog("  iext %s v%u", exts[i].extensionName, exts[i].specVersion);

    step("vkCreateInstance", 30);
    // Only the extensions the WSI needs, plus get_physical_device_properties2's 1.1 core equivalent.
    std::vector<const char*> want = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FF Resonance vkprobe";
    app.applicationVersion = 1;
    app.pEngineName = "ffr-nvn";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(want.size());
    ici.ppEnabledExtensionNames = want.data();
    r = vkCreateInstance(&ici, nullptr, &instance);
    plog("vkCreateInstance (api 1.3, VK_KHR_surface + VK_EXT_headless_surface) = %d", int(r));
    if (r != VK_SUCCESS) return false;
#define LOAD(fn) fn = (PFN_##fn)gipa(instance, #fn);
    VK_INSTANCE_FNS(LOAD)
#undef LOAD
#define CHECKFN(fn) \
    if (!fn) plog("missing instance entry point %s", #fn);
    VK_INSTANCE_FNS(CHECKFN)
#undef CHECKFN
    return vkEnumeratePhysicalDevices && vkGetPhysicalDeviceProperties && vkCreateDevice;
}

const char* device_type(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu";
    default: return "other";
    }
}

void flags_str(char* o, size_t n, uint32_t flags, const char* const* names, int count) {
    o[0] = 0;
    for (int b = 0; b < count; b++)
        if (flags & (1u << b) && names[b]) {
            size_t l = strlen(o);
            snprintf(o + l, n - l, "%s%s", l ? "|" : "", names[b]);
        }
    if (!o[0]) snprintf(o, n, "-");
}

void log_memory() {
    step("memory properties");
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 mp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    const bool has_budget = has_dev_ext(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (has_budget) mp2.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(physical, &mp2);
    mem_props = mp2.memoryProperties;
    plog("memory heaps: %u", mem_props.memoryHeapCount);
    for (uint32_t i = 0; i < mem_props.memoryHeapCount; i++) {
        const VkMemoryHeap& h = mem_props.memoryHeaps[i];
        if (has_budget)
            plog("  heap %u: %llu MiB flags 0x%x%s; budget %llu MiB, usage %llu MiB", i,
                 (unsigned long long)(h.size >> 20), h.flags, h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                 (unsigned long long)(budget.heapBudget[i] >> 20), (unsigned long long)(budget.heapUsage[i] >> 20));
        else
            plog("  heap %u: %llu MiB flags 0x%x%s", i, (unsigned long long)(h.size >> 20), h.flags,
                 h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "");
    }
    static const char* const kTypeFlags[] = {"DEVICE_LOCAL", "HOST_VISIBLE", "HOST_COHERENT", "HOST_CACHED",
                                             "LAZY", "PROTECTED", "DEVICE_COHERENT_AMD", "DEVICE_UNCACHED_AMD"};
    plog("memory types: %u", mem_props.memoryTypeCount);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++) {
        char f[160];
        flags_str(f, sizeof f, mem_props.memoryTypes[i].propertyFlags, kTypeFlags, 8);
        plog("  type %2u: heap %u, flags 0x%03x %s", i, mem_props.memoryTypes[i].heapIndex,
             mem_props.memoryTypes[i].propertyFlags, f);
    }
}

void log_queues() {
    step("queue families");
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> q(n);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, q.data());
    static const char* const kQueueFlags[] = {"GRAPHICS", "COMPUTE", "TRANSFER", "SPARSE", "PROTECTED",
                                              "VIDEO_DECODE", "VIDEO_ENCODE", nullptr, "OPTICAL_FLOW"};
    plog("queue families: %u", n);
    queue_family = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        char f[160];
        flags_str(f, sizeof f, q[i].queueFlags, kQueueFlags, 9);
        plog("  family %u: %u queue(s), %s, timestampValidBits %u, granularity %ux%ux%u", i, q[i].queueCount, f,
             q[i].timestampValidBits, q[i].minImageTransferGranularity.width,
             q[i].minImageTransferGranularity.height, q[i].minImageTransferGranularity.depth);
        if (queue_family == UINT32_MAX && (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) queue_family = i;
    }
    plog("using queue family %u", queue_family);
}

// Every property struct the front end branches on.
VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
VkPhysicalDevicePushDescriptorPropertiesKHR p_push{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
VkPhysicalDeviceExternalMemoryHostPropertiesEXT p_emh{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT p_gpl{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
VkPhysicalDeviceTransformFeedbackPropertiesEXT p_xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT};
VkPhysicalDeviceCustomBorderColorPropertiesEXT p_cbc{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
VkPhysicalDeviceRobustness2PropertiesEXT p_rob2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT};
VkPhysicalDeviceExtendedDynamicState3PropertiesEXT p_eds3{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT};
VkPhysicalDeviceMapMemoryPlacedPropertiesEXT p_placed{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR p_div{
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR};

bool log_properties() {
    step("vkEnumeratePhysicalDevices", 30);
    uint32_t n = 0;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, nullptr);
    plog("physical devices: %u (result %d)", n, int(r));
    if (!n) return false;
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(instance, &n, pds.data());
    physical = pds[0];

    step("vkGetPhysicalDeviceProperties2");
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    void** tail = &p2.pNext;
    auto chain = [&](auto& s) { *tail = &s; tail = &s.pNext; };
    chain(p11), chain(p12), chain(p13), chain(p_push), chain(p_emh), chain(p_gpl), chain(p_xfb), chain(p_cbc);
    chain(p_rob2), chain(p_eds3), chain(p_placed), chain(p_div);
    vkGetPhysicalDeviceProperties2(physical, &p2);
    props = p2.properties;
    api_version = props.apiVersion;
    plog("device: %s", props.deviceName);
    plog("  type %s, vendor 0x%04x, device 0x%04x", device_type(props.deviceType), props.vendorID, props.deviceID);
    plog("  api %u.%u.%u, driver version 0x%08x (%u.%u.%u)", VK_API_VERSION_MAJOR(props.apiVersion),
         VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion), props.driverVersion,
         VK_API_VERSION_MAJOR(props.driverVersion), VK_API_VERSION_MINOR(props.driverVersion),
         VK_API_VERSION_PATCH(props.driverVersion));
    plog("  driver id %d, name '%s', info '%s', conformance %u.%u.%u.%u", int(p12.driverID), p12.driverName,
         p12.driverInfo, p12.conformanceVersion.major, p12.conformanceVersion.minor, p12.conformanceVersion.subminor,
         p12.conformanceVersion.patch);
    const VkPhysicalDeviceLimits& L = props.limits;
    plog("limits: maxImageDimension1D %u 2D %u 3D %u Cube %u, maxImageArrayLayers %u, maxTexelBufferElements %u",
         L.maxImageDimension1D, L.maxImageDimension2D, L.maxImageDimension3D, L.maxImageDimensionCube,
         L.maxImageArrayLayers, L.maxTexelBufferElements);
    plog("limits: maxPushConstantsSize %u, maxUniformBufferRange %u, maxStorageBufferRange %u, maxBoundDescriptorSets %u",
         L.maxPushConstantsSize, L.maxUniformBufferRange, L.maxStorageBufferRange, L.maxBoundDescriptorSets);
    plog("limits: per stage: samplers %u, UBOs %u, SSBOs %u, sampled images %u, storage images %u, resources %u",
         L.maxPerStageDescriptorSamplers, L.maxPerStageDescriptorUniformBuffers,
         L.maxPerStageDescriptorStorageBuffers, L.maxPerStageDescriptorSampledImages,
         L.maxPerStageDescriptorStorageImages, L.maxPerStageResources);
    plog("limits: minUBOAlign %llu, minSSBOAlign %llu, minTexelBufferAlign %llu, nonCoherentAtomSize %llu, "
         "bufferImageGranularity %llu, minMemoryMapAlignment %zu",
         (unsigned long long)L.minUniformBufferOffsetAlignment, (unsigned long long)L.minStorageBufferOffsetAlignment,
         (unsigned long long)L.minTexelBufferOffsetAlignment, (unsigned long long)L.nonCoherentAtomSize,
         (unsigned long long)L.bufferImageGranularity, L.minMemoryMapAlignment);
    plog("limits: maxMemoryAllocationCount %u, maxSamplerAllocationCount %u, maxVertexInputAttributes %u bindings %u "
         "stride %u, maxColorAttachments %u, maxViewports %u, maxSamplerAnisotropy %.0f",
         L.maxMemoryAllocationCount, L.maxSamplerAllocationCount, L.maxVertexInputAttributes,
         L.maxVertexInputBindings, L.maxVertexInputBindingStride, L.maxColorAttachments, L.maxViewports,
         L.maxSamplerAnisotropy);
    plog("limits: compute shared %u, workgroup invocations %u, size %ux%ux%u, framebuffer %ux%u layers %u, "
         "color samples 0x%x depth samples 0x%x, timestampPeriod %.3f ns, maxClipDistances %u maxCullDistances %u",
         L.maxComputeSharedMemorySize, L.maxComputeWorkGroupInvocations, L.maxComputeWorkGroupSize[0],
         L.maxComputeWorkGroupSize[1], L.maxComputeWorkGroupSize[2], L.maxFramebufferWidth, L.maxFramebufferHeight,
         L.maxFramebufferLayers, L.framebufferColorSampleCounts, L.framebufferDepthSampleCounts, L.timestampPeriod,
         L.maxClipDistances, L.maxCullDistances);
    plog("limits: geometry output vertices %u components %u invocations %u, tess gen level %u patch size %u",
         L.maxGeometryOutputVertices, L.maxGeometryTotalOutputComponents, L.maxGeometryShaderInvocations,
         L.maxTessellationGenerationLevel, L.maxTessellationPatchSize);
    plog("subgroup: size %u, stages 0x%x, ops 0x%x, quad ops in all stages %s; size control %u..%u, required-size "
         "stages 0x%x", p11.subgroupSize, p11.subgroupSupportedStages, p11.subgroupSupportedOperations,
         yn(p11.subgroupQuadOperationsInAllStages), p13.minSubgroupSize, p13.maxSubgroupSize,
         p13.requiredSubgroupSizeStages);
    plog("1.1: maxMultiviewViewCount %u, maxPerSetDescriptors %u, maxMemoryAllocationSize %llu MiB",
         p11.maxMultiviewViewCount, p11.maxPerSetDescriptors, (unsigned long long)(p11.maxMemoryAllocationSize >> 20));
    plog("1.2 descriptor indexing: maxUpdateAfterBindDescriptorsInAllPools %u, UAB per stage: samplers %u UBOs %u "
         "SSBOs %u sampled %u storage %u; nonUniformIndexingNative sampled %s storage-buf %s",
         p12.maxUpdateAfterBindDescriptorsInAllPools, p12.maxPerStageDescriptorUpdateAfterBindSamplers,
         p12.maxPerStageDescriptorUpdateAfterBindUniformBuffers, p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
         p12.maxPerStageDescriptorUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindStorageImages,
         yn(p12.shaderSampledImageArrayNonUniformIndexingNative),
         yn(p12.shaderStorageBufferArrayNonUniformIndexingNative));
    plog("1.2: float controls denorm32 preserve %s flush %s, rte32 %s, filterMinmax %s, maxTimelineSemaphoreValueDiff "
         "%llu, framebufferIntegerColorSampleCounts 0x%x",
         yn(p12.shaderDenormPreserveFloat32), yn(p12.shaderDenormFlushToZeroFloat32),
         yn(p12.shaderRoundingModeRTEFloat32), yn(p12.filterMinmaxSingleComponentFormats),
         (unsigned long long)p12.maxTimelineSemaphoreValueDifference, p12.framebufferIntegerColorSampleCounts);
    plog("1.3: maxInlineUniformBlockSize %u, maxBufferSize %llu MiB, storageTexelBufferOffsetAlignment %llu, "
         "uniformTexelBufferOffsetAlignment %llu", p13.maxInlineUniformBlockSize,
         (unsigned long long)(p13.maxBufferSize >> 20), (unsigned long long)p13.storageTexelBufferOffsetAlignmentBytes,
         (unsigned long long)p13.uniformTexelBufferOffsetAlignmentBytes);
    plog("push descriptors: maxPushDescriptors %u", p_push.maxPushDescriptors);
    plog("external memory host: minImportedHostPointerAlignment %llu",
         (unsigned long long)p_emh.minImportedHostPointerAlignment);
    plog("GPL: fastLinking %s, independentInterpolationDecoration %s",
         yn(p_gpl.graphicsPipelineLibraryFastLinking),
         yn(p_gpl.graphicsPipelineLibraryIndependentInterpolationDecoration));
    plog("transform feedback: streams %u, buffers %u, bufferSize %llu, queries %s, rasterizationStreamSelect %s, "
         "draw %s", p_xfb.maxTransformFeedbackStreams, p_xfb.maxTransformFeedbackBuffers,
         (unsigned long long)p_xfb.maxTransformFeedbackBufferSize, yn(p_xfb.transformFeedbackQueries),
         yn(p_xfb.transformFeedbackRasterizationStreamSelect), yn(p_xfb.transformFeedbackDraw));
    plog("custom border color: maxCustomBorderColorSamplers %u", p_cbc.maxCustomBorderColorSamplers);
    plog("robustness2: robustStorageBufferAccessSizeAlignment %llu, robustUniformBufferAccessSizeAlignment %llu",
         (unsigned long long)p_rob2.robustStorageBufferAccessSizeAlignment,
         (unsigned long long)p_rob2.robustUniformBufferAccessSizeAlignment);
    plog("EDS3: dynamicPrimitiveTopologyUnrestricted %s", yn(p_eds3.dynamicPrimitiveTopologyUnrestricted));
    plog("map memory placed: minPlacedMemoryMapAlignment %llu",
         (unsigned long long)p_placed.minPlacedMemoryMapAlignment);
    plog("vertex attribute divisor: maxVertexAttribDivisor %u, nonzero instance %s", p_div.maxVertexAttribDivisor,
         yn(p_div.supportsNonZeroFirstInstance));
    return true;
}

void log_extensions() {
    step("vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    VkResult r = vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, nullptr);
    dev_exts.resize(n);
    if (n) r = vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, dev_exts.data());
    dev_exts.resize(n);
    plog("device extensions: %u (result %d)", n, int(r));
    for (const VkExtensionProperties& e : dev_exts) plog("  dext %s v%u", e.extensionName, e.specVersion);
    static const char* const kWatch[] = {
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
        VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
        VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME,
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
        VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME,
        VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VK_EXT_DEVICE_FAULT_EXTENSION_NAME,
        VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME,
        VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME,
        VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_5_EXTENSION_NAME, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME,
        VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME, VK_EXT_4444_FORMATS_EXTENSION_NAME,
        VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME, VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME,
        VK_EXT_MESH_SHADER_EXTENSION_NAME, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME,
        VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME,
        VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    for (const char* w : kWatch) plog("ext %-44s %s", w, has_dev_ext(w) ? "YES" : "no");
}

// The feature structs: filled by the driver, then the same chain goes to vkCreateDevice (as TotK's vk_device.c).
struct Features {
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceDepthClipControlFeaturesEXT clip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceConditionalRenderingFeaturesEXT cond{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesEXT rob2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clip_enable{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    VkPhysicalDeviceIndexTypeUint8FeaturesKHR u8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR};
    VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR div{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR};
    VkPhysicalDeviceColorWriteEnableFeaturesEXT cwe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT};
    VkPhysicalDevice4444FormatsFeaturesEXT f4444{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesKHR line{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR};
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT fsi{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
};
Features g_feat;
std::vector<const char*> g_enable;  // device extensions for the full device

void build_feature_chain() {
    Features& c = g_feat;
    void** tail = &c.f2.pNext;
    auto chain = [&](auto& s) { *tail = &s; tail = &s.pNext; };
    chain(c.f11), chain(c.f12), chain(c.f13);
    // TotK's required device extensions
    g_enable = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    for (const char* e : {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME})
        if (has_dev_ext(e)) g_enable.push_back(e);
    if (has_dev_ext(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) chain(c.clip);
    auto opt = [&](const char* name, auto& s) {
        if (has_dev_ext(name)) {
            g_enable.push_back(name);
            chain(s);
        }
    };
    opt(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, c.cbc);
    opt(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, c.eds);
    opt(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, c.eds2);
    opt(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME, c.eds3);
    opt(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, c.vids);
    opt(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME, c.cond);
    opt(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME, c.xfb);
    opt(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, c.pv);
    opt(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, c.rob2);
    opt(VK_EXT_DEVICE_FAULT_EXTENSION_NAME, c.fault);
    opt(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, c.fsi);
    opt(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, c.clip_enable);
    opt(VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME, c.u8);
    opt(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, c.div);
    opt(VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME, c.cwe);
    opt(VK_EXT_4444_FORMATS_EXTENSION_NAME, c.f4444);
    opt(VK_KHR_LINE_RASTERIZATION_EXTENSION_NAME, c.line);
    if (has_dev_ext(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && has_dev_ext(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        g_enable.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        g_enable.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        chain(c.gpl);
    }
    if (has_dev_ext(VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME) && has_dev_ext(VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) {
        g_enable.push_back(VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);
        g_enable.push_back(VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
        chain(c.placed);
    }
    for (const char* e : {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
                          VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME})
        if (has_dev_ext(e)) g_enable.push_back(e);
}

void log_features() {
    step("vkGetPhysicalDeviceFeatures2");
    build_feature_chain();
    vkGetPhysicalDeviceFeatures2(physical, &g_feat.f2);
    const Features& c = g_feat;
    const VkPhysicalDeviceFeatures& f = c.f2.features;
    plog("features 1.0: robustBufferAccess %s geometryShader %s tessellationShader %s shaderInt64 %s shaderFloat64 %s "
         "shaderInt16 %s samplerAnisotropy %s independentBlend %s dualSrcBlend %s logicOp %s",
         yn(f.robustBufferAccess), yn(f.geometryShader), yn(f.tessellationShader), yn(f.shaderInt64),
         yn(f.shaderFloat64), yn(f.shaderInt16), yn(f.samplerAnisotropy), yn(f.independentBlend), yn(f.dualSrcBlend),
         yn(f.logicOp));
    plog("features 1.0: textureCompressionBC %s ETC2 %s ASTC_LDR %s depthClamp %s depthBiasClamp %s depthBounds %s "
         "fillModeNonSolid %s wideLines %s largePoints %s multiViewport %s multiDrawIndirect %s",
         yn(f.textureCompressionBC), yn(f.textureCompressionETC2), yn(f.textureCompressionASTC_LDR),
         yn(f.depthClamp), yn(f.depthBiasClamp), yn(f.depthBounds), yn(f.fillModeNonSolid), yn(f.wideLines),
         yn(f.largePoints), yn(f.multiViewport), yn(f.multiDrawIndirect));
    plog("features 1.0: storageImageWriteWithoutFormat %s readWithoutFormat %s vertexPipelineStoresAndAtomics %s "
         "fragmentStoresAndAtomics %s clipDistance %s cullDistance %s imageCubeArray %s sampleRateShading %s "
         "occlusionQueryPrecise %s pipelineStatisticsQuery %s imageGatherExtended %s",
         yn(f.shaderStorageImageWriteWithoutFormat), yn(f.shaderStorageImageReadWithoutFormat),
         yn(f.vertexPipelineStoresAndAtomics), yn(f.fragmentStoresAndAtomics), yn(f.shaderClipDistance),
         yn(f.shaderCullDistance), yn(f.imageCubeArray), yn(f.sampleRateShading), yn(f.occlusionQueryPrecise),
         yn(f.pipelineStatisticsQuery), yn(f.shaderImageGatherExtended));
    plog("features 1.1: storageBuffer16BitAccess %s uniformAndStorageBuffer16BitAccess %s multiview %s "
         "shaderDrawParameters %s variablePointers %s",
         yn(c.f11.storageBuffer16BitAccess), yn(c.f11.uniformAndStorageBuffer16BitAccess), yn(c.f11.multiview),
         yn(c.f11.shaderDrawParameters), yn(c.f11.variablePointers));
    plog("features 1.2: descriptorIndexing %s timelineSemaphore %s bufferDeviceAddress %s shaderFloat16 %s "
         "shaderInt8 %s storageBuffer8BitAccess %s scalarBlockLayout %s uniformBufferStandardLayout %s "
         "hostQueryReset %s samplerFilterMinmax %s drawIndirectCount %s vulkanMemoryModel %s "
         "samplerMirrorClampToEdge %s shaderOutputLayer %s shaderOutputViewportIndex %s separateDepthStencilLayouts %s "
         "imagelessFramebuffer %s",
         yn(c.f12.descriptorIndexing), yn(c.f12.timelineSemaphore), yn(c.f12.bufferDeviceAddress),
         yn(c.f12.shaderFloat16), yn(c.f12.shaderInt8), yn(c.f12.storageBuffer8BitAccess),
         yn(c.f12.scalarBlockLayout), yn(c.f12.uniformBufferStandardLayout), yn(c.f12.hostQueryReset),
         yn(c.f12.samplerFilterMinmax), yn(c.f12.drawIndirectCount), yn(c.f12.vulkanMemoryModel),
         yn(c.f12.samplerMirrorClampToEdge), yn(c.f12.shaderOutputLayer), yn(c.f12.shaderOutputViewportIndex),
         yn(c.f12.separateDepthStencilLayouts), yn(c.f12.imagelessFramebuffer));
    plog("features 1.2 descriptor indexing: sampledImageNonUniform %s storageBufferNonUniform %s "
         "storageImageNonUniform %s UAB sampledImage %s storageImage %s storageBuffer %s uniformBuffer %s "
         "updateUnusedWhilePending %s partiallyBound %s variableDescriptorCount %s runtimeDescriptorArray %s",
         yn(c.f12.shaderSampledImageArrayNonUniformIndexing), yn(c.f12.shaderStorageBufferArrayNonUniformIndexing),
         yn(c.f12.shaderStorageImageArrayNonUniformIndexing), yn(c.f12.descriptorBindingSampledImageUpdateAfterBind),
         yn(c.f12.descriptorBindingStorageImageUpdateAfterBind),
         yn(c.f12.descriptorBindingStorageBufferUpdateAfterBind),
         yn(c.f12.descriptorBindingUniformBufferUpdateAfterBind),
         yn(c.f12.descriptorBindingUpdateUnusedWhilePending), yn(c.f12.descriptorBindingPartiallyBound),
         yn(c.f12.descriptorBindingVariableDescriptorCount), yn(c.f12.runtimeDescriptorArray));
    plog("features 1.3: dynamicRendering %s synchronization2 %s maintenance4 %s demoteToHelper %s robustImageAccess %s "
         "inlineUniformBlock %s subgroupSizeControl %s computeFullSubgroups %s pipelineCreationCacheControl %s "
         "terminateInvocation %s zeroInitializeWorkgroupMemory %s",
         yn(c.f13.dynamicRendering), yn(c.f13.synchronization2), yn(c.f13.maintenance4),
         yn(c.f13.shaderDemoteToHelperInvocation), yn(c.f13.robustImageAccess), yn(c.f13.inlineUniformBlock),
         yn(c.f13.subgroupSizeControl), yn(c.f13.computeFullSubgroups), yn(c.f13.pipelineCreationCacheControl),
         yn(c.f13.shaderTerminateInvocation), yn(c.f13.shaderZeroInitializeWorkgroupMemory));
    plog("features ext: depthClipControl %s customBorderColors %s (withoutFormat %s) EDS %s EDS2 %s (logicOp %s "
         "patchControlPoints %s) vertexInputDynamicState %s conditionalRendering %s transformFeedback %s "
         "geometryStreams %s provokingVertexLast %s",
         yn(c.clip.depthClipControl), yn(c.cbc.customBorderColors), yn(c.cbc.customBorderColorWithoutFormat),
         yn(c.eds.extendedDynamicState), yn(c.eds2.extendedDynamicState2), yn(c.eds2.extendedDynamicState2LogicOp),
         yn(c.eds2.extendedDynamicState2PatchControlPoints), yn(c.vids.vertexInputDynamicState),
         yn(c.cond.conditionalRendering), yn(c.xfb.transformFeedback), yn(c.xfb.geometryStreams),
         yn(c.pv.provokingVertexLast));
    plog("features EDS3: polygonMode %s rasterSamples %s depthClampEnable %s logicOpEnable %s colorBlendEnable %s "
         "colorBlendEquation %s colorWriteMask %s depthClipEnable %s depthClipNegativeOneToOne %s "
         "rasterizationStream %s alphaToCoverage %s lineRasterizationMode %s provokingVertexMode %s",
         yn(c.eds3.extendedDynamicState3PolygonMode), yn(c.eds3.extendedDynamicState3RasterizationSamples),
         yn(c.eds3.extendedDynamicState3DepthClampEnable), yn(c.eds3.extendedDynamicState3LogicOpEnable),
         yn(c.eds3.extendedDynamicState3ColorBlendEnable), yn(c.eds3.extendedDynamicState3ColorBlendEquation),
         yn(c.eds3.extendedDynamicState3ColorWriteMask), yn(c.eds3.extendedDynamicState3DepthClipEnable),
         yn(c.eds3.extendedDynamicState3DepthClipNegativeOneToOne),
         yn(c.eds3.extendedDynamicState3RasterizationStream), yn(c.eds3.extendedDynamicState3AlphaToCoverageEnable),
         yn(c.eds3.extendedDynamicState3LineRasterizationMode), yn(c.eds3.extendedDynamicState3ProvokingVertexMode));
    plog("features ext: robustBufferAccess2 %s robustImageAccess2 %s nullDescriptor %s deviceFault %s "
         "graphicsPipelineLibrary %s memoryMapPlaced %s memoryMapRangePlaced %s memoryUnmapReserve %s "
         "depthClipEnable %s indexTypeUint8 %s vertexAttributeInstanceRateDivisor %s colorWriteEnable %s "
         "formatA4R4G4B4 %s fragmentShaderPixelInterlock %s",
         yn(c.rob2.robustBufferAccess2), yn(c.rob2.robustImageAccess2), yn(c.rob2.nullDescriptor),
         yn(c.fault.deviceFault), yn(c.gpl.graphicsPipelineLibrary), yn(c.placed.memoryMapPlaced),
         yn(c.placed.memoryMapRangePlaced), yn(c.placed.memoryUnmapReserve), yn(c.clip_enable.depthClipEnable),
         yn(c.u8.indexTypeUint8), yn(c.div.vertexAttributeInstanceRateDivisor), yn(c.cwe.colorWriteEnable),
         yn(c.f4444.formatA4R4G4B4), yn(c.fsi.fragmentShaderPixelInterlock));

    // What TotK's vk_device.c pick_device/create_device refuse a device for, and the fallbacks of vk_caps.c.
    std::vector<const char*> miss;
    if (VK_API_VERSION_MINOR(api_version) < 3 && VK_API_VERSION_MAJOR(api_version) == 1) miss.push_back("Vulkan 1.3");
    for (const char* e : {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                          VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME})
        if (strcmp(e, VK_KHR_SWAPCHAIN_EXTENSION_NAME) && !has_dev_ext(e)) miss.push_back(e);
    if (!c.f12.timelineSemaphore) miss.push_back("timelineSemaphore");
    if (!c.f13.dynamicRendering) miss.push_back("dynamicRendering");
    if (!c.f13.synchronization2) miss.push_back("synchronization2");
    if (!f.shaderStorageImageWriteWithoutFormat) miss.push_back("shaderStorageImageWriteWithoutFormat");
    if (!c.clip.depthClipControl) miss.push_back("depthClipControl");
    if (!f.shaderInt64) miss.push_back("shaderInt64");
    if (!f.samplerAnisotropy) miss.push_back("samplerAnisotropy");
    if (!f.independentBlend) miss.push_back("independentBlend");
    if (!f.geometryShader) miss.push_back("geometryShader");
    if (!f.textureCompressionBC) miss.push_back("textureCompressionBC");
    std::string list;
    for (const char* m : miss) list += std::string(list.empty() ? "" : ", ") + m;
    plog("totk-required: %s", miss.empty() ? "all present" : ("MISSING " + list).c_str());
    const bool pin32 = c.f13.subgroupSizeControl && p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32;
    plog("totk-fallbacks: float64 %s, SSBO align %llu (%s), GPL %s (feature %s, fastLinking %s), subgroup 32-pin %s "
         "(size %u), host import %s, ASTC %s",
         f.shaderFloat64 ? "native" : "softfloat64", (unsigned long long)props.limits.minStorageBufferOffsetAlignment,
         props.limits.minStorageBufferOffsetAlignment > 4 ? "rounded storage path" : "exact",
         c.gpl.graphicsPipelineLibrary && p_gpl.graphicsPipelineLibraryFastLinking ? "on" : "off (whole pipelines)",
         yn(c.gpl.graphicsPipelineLibrary), yn(p_gpl.graphicsPipelineLibraryFastLinking),
         pin32 ? "possible" : "no (stages run at device size)", p11.subgroupSize,
         has_dev_ext(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) ? "advertised (see host-import test)"
                                                                 : "absent (mirror mode)",
         f.textureCompressionASTC_LDR ? "native/emulated by driver" : "not supported (runtime decode)");
}

// ---- formats ----------------------------------------------------------------------------------------------------

struct FormatName {
    VkFormat format;
    const char* name;
};
#define FMT(f) {VK_FORMAT_##f, #f}
const FormatName kFormats[] = {
    FMT(BC1_RGB_UNORM_BLOCK), FMT(BC1_RGBA_UNORM_BLOCK), FMT(BC1_RGBA_SRGB_BLOCK), FMT(BC2_UNORM_BLOCK),
    FMT(BC2_SRGB_BLOCK), FMT(BC3_UNORM_BLOCK), FMT(BC3_SRGB_BLOCK), FMT(BC4_UNORM_BLOCK), FMT(BC4_SNORM_BLOCK),
    FMT(BC5_UNORM_BLOCK), FMT(BC5_SNORM_BLOCK), FMT(BC6H_UFLOAT_BLOCK), FMT(BC6H_SFLOAT_BLOCK), FMT(BC7_UNORM_BLOCK),
    FMT(BC7_SRGB_BLOCK), FMT(ASTC_4x4_UNORM_BLOCK), FMT(ASTC_4x4_SRGB_BLOCK), FMT(ASTC_5x4_UNORM_BLOCK),
    FMT(ASTC_5x5_UNORM_BLOCK), FMT(ASTC_6x5_UNORM_BLOCK), FMT(ASTC_6x6_UNORM_BLOCK), FMT(ASTC_6x6_SRGB_BLOCK),
    FMT(ASTC_8x5_UNORM_BLOCK), FMT(ASTC_8x6_UNORM_BLOCK), FMT(ASTC_8x8_UNORM_BLOCK), FMT(ASTC_8x8_SRGB_BLOCK),
    FMT(ASTC_10x5_UNORM_BLOCK), FMT(ASTC_10x6_UNORM_BLOCK), FMT(ASTC_10x8_UNORM_BLOCK), FMT(ASTC_10x10_UNORM_BLOCK),
    FMT(ASTC_12x10_UNORM_BLOCK), FMT(ASTC_12x12_UNORM_BLOCK), FMT(ETC2_R8G8B8_UNORM_BLOCK),
    FMT(ETC2_R8G8B8A8_UNORM_BLOCK), FMT(EAC_R11_UNORM_BLOCK),
    FMT(R8G8B8A8_UNORM), FMT(R8G8B8A8_SRGB), FMT(R8G8B8A8_SNORM), FMT(R8G8B8A8_UINT), FMT(B8G8R8A8_UNORM),
    FMT(B8G8R8A8_SRGB), FMT(A2B10G10R10_UNORM_PACK32), FMT(A2R10G10B10_UNORM_PACK32), FMT(B10G11R11_UFLOAT_PACK32),
    FMT(E5B9G9R9_UFLOAT_PACK32), FMT(R16G16B16A16_SFLOAT), FMT(R16G16B16A16_UNORM), FMT(R32G32B32A32_SFLOAT),
    FMT(R32G32B32A32_UINT), FMT(R8_UNORM), FMT(R8G8_UNORM), FMT(R16_UNORM), FMT(R16_SFLOAT), FMT(R16G16_SFLOAT),
    FMT(R16G16_UNORM), FMT(R32_SFLOAT), FMT(R32_UINT), FMT(R32G32_SFLOAT), FMT(R5G6B5_UNORM_PACK16),
    FMT(B5G6R5_UNORM_PACK16), FMT(A1R5G5B5_UNORM_PACK16), FMT(R5G5B5A1_UNORM_PACK16), FMT(R4G4B4A4_UNORM_PACK16),
    FMT(B4G4R4A4_UNORM_PACK16), FMT(A4R4G4B4_UNORM_PACK16), FMT(A4B4G4R4_UNORM_PACK16), FMT(D16_UNORM),
    FMT(X8_D24_UNORM_PACK32), FMT(D24_UNORM_S8_UINT), FMT(D32_SFLOAT), FMT(D32_SFLOAT_S8_UINT), FMT(S8_UINT),
    FMT(D16_UNORM_S8_UINT)};
#undef FMT

// S sampled, F linear filter, C color attachment, B blend, D depth/stencil, I storage image, A image atomic,
// t transfer src+dst, V vertex buffer, U uniform texel, W storage texel, x blit src, X blit dst.
void feature_letters(char* o, VkFormatFeatureFlags f) {
    struct {
        VkFormatFeatureFlags bit;
        char c;
    } const k[] = {{VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, 'S'},
                   {VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, 'F'},
                   {VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, 'C'},
                   {VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT, 'B'},
                   {VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT, 'D'},
                   {VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, 'I'},
                   {VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT, 'A'},
                   {VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT, 't'},
                   {VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT, 'V'},
                   {VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT, 'U'},
                   {VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT, 'W'},
                   {VK_FORMAT_FEATURE_BLIT_SRC_BIT, 'x'},
                   {VK_FORMAT_FEATURE_BLIT_DST_BIT, 'X'}};
    int n = 0;
    for (const auto& e : k) o[n++] = (f & e.bit) == e.bit ? e.c : '.';
    o[n] = 0;
}

void log_formats(const char* tag, bool compressed_only) {
    plog("%s: letters = Sampled Filter Color Blend Depth storageImage Atomic transfer Vertexbuf Uniformtexel "
         "Wstoragetexel x(blitsrc) X(blitdst)", tag);
    for (const FormatName& fn : kFormats) {
        const bool compressed = strstr(fn.name, "BLOCK") != nullptr;
        if (compressed_only && !(compressed && strncmp(fn.name, "ASTC", 4) == 0)) continue;
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(physical, fn.format, &fp);
        char o[16], l[16], b[16];
        feature_letters(o, fp.optimalTilingFeatures);
        feature_letters(l, fp.linearTilingFeatures);
        feature_letters(b, fp.bufferFeatures);
        plog("%s %-26s optimal %s 0x%08x  linear %s  buffer %s%s", tag, fn.name, o, fp.optimalTilingFeatures, l, b,
             fp.optimalTilingFeatures ? "" : "  UNSUPPORTED");
    }
}

// ---- device -----------------------------------------------------------------------------------------------------

bool create_device() {
    step("vkCreateDevice (full feature set, TotK style)", 60);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &g_feat.f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(g_enable.size());
    dci.ppEnabledExtensionNames = g_enable.data();
    plog("enabling %zu device extensions:", g_enable.size());
    for (const char* e : g_enable) plog("  enable %s", e);
    const uint64_t t = now_ns();
    VkResult r = vkCreateDevice(physical, &dci, nullptr, &device);
    plog("vkCreateDevice (full) = %d in %.1f ms", int(r), (now_ns() - t) / 1e6);
    if (r != VK_SUCCESS) {
        step("vkCreateDevice (minimal: swapchain only)", 60);
        const char* only[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        dci.pNext = nullptr;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = only;
        g_enable.assign(only, only + 1);
        r = vkCreateDevice(physical, &dci, nullptr, &device);
        plog("vkCreateDevice (minimal) = %d", int(r));
        if (r != VK_SUCCESS) return false;
    }
    step("load device entry points");
#define LOAD(fn) fn = (PFN_##fn)vkGetDeviceProcAddr(device, #fn);
    VK_DEVICE_FNS(LOAD)
#undef LOAD
    bool ok = true;
#define CHECKFN(fn)                                       \
    if (!fn) {                                            \
        plog("missing device entry point %s", #fn);       \
        ok = false;                                       \
    }
    VK_DEVICE_FNS(CHECKFN)
#undef CHECKFN
    auto opt = [](const char* a, const char* b) {
        PFN_vkVoidFunction f = vkGetDeviceProcAddr(device, a);
        if (!f && b) f = vkGetDeviceProcAddr(device, b);
        return f;
    };
    pvkCmdBeginRendering = (PFN_vkCmdBeginRendering)opt("vkCmdBeginRendering", "vkCmdBeginRenderingKHR");
    pvkCmdEndRendering = (PFN_vkCmdEndRendering)opt("vkCmdEndRendering", "vkCmdEndRenderingKHR");
    pvkCmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)opt("vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR");
    pvkGetMemoryHostPointerPropertiesEXT =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)opt("vkGetMemoryHostPointerPropertiesEXT", nullptr);
    pvkMapMemory2KHR = (PFN_vkMapMemory2KHR)opt("vkMapMemory2KHR", "vkMapMemory2");
    pvkUnmapMemory2KHR = (PFN_vkUnmapMemory2KHR)opt("vkUnmapMemory2KHR", "vkUnmapMemory2");
    plog("entry points: BeginRendering %p PipelineBarrier2 %p GetMemoryHostPointerProperties %p MapMemory2 %p",
         (void*)pvkCmdBeginRendering, (void*)pvkCmdPipelineBarrier2, (void*)pvkGetMemoryHostPointerPropertiesEXT,
         (void*)pvkMapMemory2KHR);
    vkGetDeviceQueue(device, queue_family, 0, &queue);
    plog("queue %p", (void*)queue);
    return ok;
}

// ---- swapchain and frames ---------------------------------------------------------------------------------------

constexpr uint32_t kW = ps4kit::kScreenWidth, kH = ps4kit::kScreenHeight;
VkSurfaceKHR surface;
VkSwapchainKHR swapchain;
VkFormat sc_format;
std::vector<VkImage> sc_images;
std::vector<VkImageView> g_views;
std::vector<VkFramebuffer> framebuffers;
VkRenderPass render_pass;
struct Frame {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired, rendered;
};
Frame frames[2];
VkQueryPool queries;
bool timestamps;
constexpr uint64_t kFenceTimeout = 2000000000ull;  // 2 s

bool create_swapchain() {
    step("vkCreateHeadlessSurfaceEXT");
    VkHeadlessSurfaceCreateInfoEXT hci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkResult r = vkCreateHeadlessSurfaceEXT(instance, &hci, nullptr, &surface);
    plog("vkCreateHeadlessSurfaceEXT = %d", int(r));
    if (r != VK_SUCCESS) return false;
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(physical, queue_family, surface, &supported);
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
    plog("surface: present support %s, images %u..%u, extent %ux%u, usage 0x%x", yn(supported), caps.minImageCount,
         caps.maxImageCount, caps.currentExtent.width, caps.currentExtent.height, caps.supportedUsageFlags);
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &n, formats.data());
    for (uint32_t i = 0; i < n; i++) plog("  surface format %d colorspace %d", int(formats[i].format), int(formats[i].colorSpace));
    uint32_t nm = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &nm, nullptr);
    std::vector<VkPresentModeKHR> modes(nm);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &nm, modes.data());
    for (uint32_t i = 0; i < nm; i++) plog("  present mode %d", int(modes[i]));
    sc_format = n ? formats[0].format : VK_FORMAT_B8G8R8A8_UNORM;

    step("vkCreateSwapchainKHR 1920x1080", 30);
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface;
    sci.minImageCount = std::max(2u, std::min(3u, caps.maxImageCount ? caps.maxImageCount : 3u));
    sci.imageFormat = sc_format;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = {kW, kH};
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    r = vkCreateSwapchainKHR(device, &sci, nullptr, &swapchain);
    plog("vkCreateSwapchainKHR (%u images, format %d, FIFO) = %d", sci.minImageCount, int(sc_format), int(r));
    if (r != VK_SUCCESS) return false;
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(device, swapchain, &ni, nullptr);
    sc_images.resize(ni);
    vkGetSwapchainImagesKHR(device, swapchain, &ni, sc_images.data());
    plog("swapchain images: %u", ni);

    step("render pass, framebuffers, command buffers");
    VkAttachmentDescription color{};
    color.format = sc_format;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &color;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    r = vkCreateRenderPass(device, &rpi, nullptr, &render_pass);
    if (r != VK_SUCCESS) {
        plog("vkCreateRenderPass = %d", int(r));
        return false;
    }
    for (VkImage img : sc_images) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = img;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = sc_format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        r = vkCreateImageView(device, &vci, nullptr, &view);
        if (r != VK_SUCCESS) {
            plog("vkCreateImageView = %d", int(r));
            return false;
        }
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = render_pass;
        fci.attachmentCount = 1;
        fci.pAttachments = &view;
        fci.width = kW;
        fci.height = kH;
        fci.layers = 1;
        VkFramebuffer fb;
        r = vkCreateFramebuffer(device, &fci, nullptr, &fb);
        if (r != VK_SUCCESS) {
            plog("vkCreateFramebuffer = %d", int(r));
            return false;
        }
        framebuffers.push_back(fb);
        g_views.push_back(view);  // also the dynamic rendering path's attachments
    }
    for (Frame& f : frames) {
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.queueFamilyIndex = queue_family;
        if (vkCreateCommandPool(device, &cpi, nullptr, &f.pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = f.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &cai, &f.cmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(device, &fci, nullptr, &f.fence) != VK_SUCCESS) return false;
        VkSemaphoreCreateInfo smi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(device, &smi, nullptr, &f.acquired);
        vkCreateSemaphore(device, &smi, nullptr, &f.rendered);
    }
    VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpi.queryCount = 4;
    timestamps = props.limits.timestampPeriod > 0 && vkCreateQueryPool(device, &qpi, nullptr, &queries) == VK_SUCCESS;
    plog("swapchain ready: %zu framebuffers, GPU timestamps %s", framebuffers.size(), yn(timestamps));
    return true;
}

struct FrameTimes {
    double wait_ms = 0, acquire_ms = 0, record_ms = 0, submit_ms = 0, gpu_ms = 0;
    uint64_t presented_ns = 0;
    bool gpu_valid = false;
};

enum class ClearPath { RenderPass, DynamicRendering };

// One frame cleared to (r, g, b). False on any failure (logged).
bool frame(uint64_t index, float r, float g, float b, ClearPath path, std::vector<VkImageView>* views,
           FrameTimes* out) {
    Frame& f = frames[index & 1];
    const bool verbose = index < 3;
    uint64_t t0 = now_ns();
    VkResult res = vkWaitForFences(device, 1, &f.fence, VK_TRUE, kFenceTimeout);
    if (res != VK_SUCCESS) {
        plog("frame %llu: vkWaitForFences = %d (GPU did not finish the frame before last in 2 s)",
             (unsigned long long)index, int(res));
        return false;
    }
    uint64_t t1 = now_ns();
    out->gpu_valid = false;
    if (timestamps && index >= 2) {
        uint64_t ts[2];
        if (vkGetQueryPoolResults(device, queries, uint32_t(index & 1) * 2, 2, sizeof ts, ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            out->gpu_ms = double(ts[1] - ts[0]) * props.limits.timestampPeriod / 1e6;
            out->gpu_valid = true;
        }
    }
    vkResetFences(device, 1, &f.fence);
    uint32_t image = 0;
    if (verbose) plog("frame %llu: acquire", (unsigned long long)index);
    res = vkAcquireNextImageKHR(device, swapchain, kFenceTimeout, f.acquired, VK_NULL_HANDLE, &image);
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        plog("frame %llu: vkAcquireNextImageKHR = %d", (unsigned long long)index, int(res));
        return false;
    }
    uint64_t t2 = now_ns();
    vkResetCommandPool(device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cmd, &bi);
    if (timestamps) {
        vkCmdResetQueryPool(f.cmd, queries, uint32_t(index & 1) * 2, 2);
        vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, uint32_t(index & 1) * 2);
    }
    VkClearValue clear{};
    clear.color = {{r, g, b, 1.0f}};
    if (path == ClearPath::RenderPass) {
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = render_pass;
        rbi.framebuffer = framebuffers[image];
        rbi.renderArea = {{0, 0}, {kW, kH}};
        rbi.clearValueCount = 1;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(f.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(f.cmd);
    } else {
        // Dynamic rendering with synchronization2 barriers (both required by the TotK front end).
        VkImageMemoryBarrier2 to_att{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        to_att.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        to_att.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_att.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_att.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_att.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_att.srcQueueFamilyIndex = to_att.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_att.image = sc_images[image];
        to_att.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &to_att;
        pvkCmdPipelineBarrier2(f.cmd, &dep);
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = (*views)[image];
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue = clear;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {kW, kH}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        pvkCmdBeginRendering(f.cmd, &ri);
        pvkCmdEndRendering(f.cmd);
        VkImageMemoryBarrier2 to_present = to_att;
        to_present.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_present.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_present.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        to_present.dstAccessMask = 0;
        to_present.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        dep.pImageMemoryBarriers = &to_present;
        pvkCmdPipelineBarrier2(f.cmd, &dep);
    }
    if (timestamps)
        vkCmdWriteTimestamp(f.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, uint32_t(index & 1) * 2 + 1);
    vkEndCommandBuffer(f.cmd);
    uint64_t t3 = now_ns();

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &f.rendered;
    if (verbose) plog("frame %llu: submit (image %u)", (unsigned long long)index, image);
    res = vkQueueSubmit(queue, 1, &si, f.fence);
    if (res != VK_SUCCESS) {
        plog("frame %llu: vkQueueSubmit = %d", (unsigned long long)index, int(res));
        return false;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &f.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &image;
    if (verbose) plog("frame %llu: present", (unsigned long long)index);
    res = vkQueuePresentKHR(queue, &pi);
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        plog("frame %llu: vkQueuePresentKHR = %d", (unsigned long long)index, int(res));
        return false;
    }
    uint64_t t4 = now_ns();
    out->wait_ms = (t1 - t0) / 1e6;
    out->acquire_ms = (t2 - t1) / 1e6;
    out->record_ms = (t3 - t2) / 1e6;
    out->submit_ms = (t4 - t3) / 1e6;
    out->presented_ns = t4;
    if (verbose) plog("frame %llu: done (wait %.2f acquire %.2f record %.2f submit+present %.2f ms)",
                      (unsigned long long)index, out->wait_ms, out->acquire_ms, out->record_ms, out->submit_ms);
    return true;
}

bool run_frames(const char* name, int count, ClearPath path, uint64_t* index) {
    // Colors change every 20 frames (no per-frame flashing).
    static const float kColors[][3] = {{0.70f, 0.10f, 0.10f}, {0.10f, 0.60f, 0.15f}, {0.10f, 0.20f, 0.75f},
                                       {0.75f, 0.65f, 0.10f}, {0.60f, 0.10f, 0.60f}, {0.10f, 0.60f, 0.65f}};
    std::vector<FrameTimes> t(count);
    const uint64_t flips0 = ps4kit::flip_count();
    const uint64_t start = now_ns();
    int done = 0;
    for (int i = 0; i < count; i++) {
        const float* c = kColors[(i / 20) % 6];
        if (!frame((*index)++, c[0], c[1], c[2], path, &g_views, &t[i])) break;
        done++;
        if ((i + 1) % 30 == 0) plog("%s: %d/%d frames", name, i + 1, count);
    }
    step("vkDeviceWaitIdle after frames", 10);
    for (Frame& f : frames) {
        VkResult r = vkWaitForFences(device, 1, &f.fence, VK_TRUE, kFenceTimeout);
        if (r != VK_SUCCESS) plog("%s: final fence wait = %d", name, int(r));
    }
    const uint64_t end = now_ns();
    const uint64_t flips = ps4kit::flip_count() - flips0;
    if (done == 0) {
        plog("%s: FAILED, no frame presented", name);
        return false;
    }
    double wait = 0, acq = 0, rec = 0, sub = 0, gpu = 0, worst = 0, best = 1e9;
    int gpu_n = 0, late = 0;
    for (int i = 0; i < done; i++) {
        wait += t[i].wait_ms, acq += t[i].acquire_ms, rec += t[i].record_ms, sub += t[i].submit_ms;
        if (t[i].gpu_valid) gpu += t[i].gpu_ms, gpu_n++;
        if (i > 0) {
            const double gap = (t[i].presented_ns - t[i - 1].presented_ns) / 1e6;
            worst = std::max(worst, gap), best = std::min(best, gap);
            if (gap > 16.7 * 1.5) late++;
        }
    }
    const double avg = (end - start) / 1e6 / done;
    const double steady =
        done > 11 ? (t[done - 1].presented_ns - t[10].presented_ns) / 1e6 / (done - 11) : avg;
    plog("%s: %d/%d frames in %.1f ms: avg %.3f ms/frame (%.2f fps); steady (after frame 10) %.3f ms/frame; "
         "interval min %.2f max %.2f ms, %d late (>25 ms)", name, done, count, (end - start) / 1e6, avg, 1000.0 / avg,
         steady, best, worst, late);
    plog("%s: CPU per frame: fence wait %.3f, acquire %.3f, record %.3f, submit+present %.3f ms; GPU clear %.3f ms "
         "(%d samples); flips submitted %llu", name, wait / done, acq / done, rec / done, sub / done,
         gpu_n ? gpu / gpu_n : -1.0, gpu_n, (unsigned long long)flips);
    ps4kit::FlipInfo fi;
    if (ps4kit::flip_info(&fi))
        plog("%s: VideoOut: shown flipArg %lld, flips made %llu, current buffer %d, gpu_pending %d, pending %d", name,
             (long long)fi.shown, (unsigned long long)fi.flips_made, fi.current_buffer, fi.gpu_pending, fi.pending);
    return done == count;
}

// ---- memory tests -----------------------------------------------------------------------------------------------

int find_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & want) == want) return int(i);
    return -1;
}

// VK_EXT_external_memory_host: guest memory handed to the GPU without a copy (TotK's preferred path).
void test_host_import() {
    if (!has_dev_ext(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) || !pvkGetMemoryHostPointerPropertiesEXT) {
        plog("host-import: skipped (extension or entry point missing)");
        return;
    }
    step("host-import test", 15);
    const size_t align = std::max<size_t>(size_t(p_emh.minImportedHostPointerAlignment), 0x4000);
    const size_t size = 1 << 20;
    void* host = memalign(align, size);
    if (!host) {
        plog("host-import: memalign(%zu, %zu) failed", align, size);
        return;
    }
    memset(host, 0x5a, size);
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult r = pvkGetMemoryHostPointerPropertiesEXT(
        device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hp);
    plog("host-import: vkGetMemoryHostPointerPropertiesEXT(%p) = %d, memoryTypeBits 0x%x", host, int(r),
         hp.memoryTypeBits);
    int type = find_type(hp.memoryTypeBits, 0);
    if (r == VK_SUCCESS && type >= 0) {
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = host;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
        mai.allocationSize = size;
        mai.memoryTypeIndex = uint32_t(type);
        VkDeviceMemory mem = VK_NULL_HANDLE;
        r = vkAllocateMemory(device, &mai, nullptr, &mem);
        plog("host-import: vkAllocateMemory(import %zu KiB, type %d) = %d -> %s", size >> 10, type, int(r),
             r == VK_SUCCESS ? "WORKS" : "FAILS (front end must use mirror mode, TOTK_VK_NO_HOST_IMPORT=1)");
        if (mem) vkFreeMemory(device, mem, nullptr);
    }
    // (the block stays allocated: if the driver kept a reference despite failing, freeing it could fault later)
}

// VK_EXT_map_memory_placed: GPU memory mapped at an address the app chose (a guest address), and the GPU's
// writes seen there.
void test_placed_map() {
    if (!pvkMapMemory2KHR || !pvkUnmapMemory2KHR || !g_feat.placed.memoryMapPlaced ||
        std::find_if(g_enable.begin(), g_enable.end(), [](const char* e) {
            return !strcmp(e, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME);
        }) == g_enable.end()) {
        plog("placed-map: skipped (extension, feature or entry point missing)");
        return;
    }
    step("placed-map test", 15);
    const VkDeviceSize size = 1 << 20;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VkBuffer buf;
    VkResult r = vkCreateBuffer(device, &bci, nullptr, &buf);
    if (r != VK_SUCCESS) {
        plog("placed-map: vkCreateBuffer = %d", int(r));
        return;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buf, &req);
    int type = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type < 0) {
        plog("placed-map: no host-visible coherent type in 0x%x", req.memoryTypeBits);
        return;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = uint32_t(type);
    VkDeviceMemory mem;
    r = vkAllocateMemory(device, &mai, nullptr, &mem);
    if (r != VK_SUCCESS) {
        plog("placed-map: vkAllocateMemory = %d", int(r));
        return;
    }
    vkBindBufferMemory(device, buf, mem, 0);
    const size_t align = std::max<size_t>(size_t(p_placed.minPlacedMemoryMapAlignment), 0x4000);
    void* addr = nullptr;
    int kr = sceKernelReserveVirtualRange(&addr, size_t(req.size), 0, align);
    plog("placed-map: sceKernelReserveVirtualRange(%llu KiB, align %zu) = %#x -> %p", (unsigned long long)(req.size >> 10),
         align, kr, addr);
    if (kr) return;
    VkMemoryMapPlacedInfoEXT placed{VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT};
    placed.pPlacedAddress = addr;
    VkMemoryMapInfoKHR mi{VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, &placed};
    mi.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
    mi.memory = mem;
    mi.offset = 0;
    mi.size = VK_WHOLE_SIZE;
    void* p = nullptr;
    r = pvkMapMemory2KHR(device, &mi, &p);
    plog("placed-map: vkMapMemory2KHR(placed at %p) = %d -> %p%s", addr, int(r), p,
         r == VK_SUCCESS && p == addr ? " (at the requested address)" : "");
    if (r != VK_SUCCESS) return;
    uint32_t* w = static_cast<uint32_t*>(p);
    for (size_t i = 0; i < 2048; i++) w[i] = 0x11111111u;  // [0, 8 KiB)

    // The GPU writes [4 KiB, 8 KiB) through the buffer.
    Frame& f = frames[0];
    vkWaitForFences(device, 1, &f.fence, VK_TRUE, kFenceTimeout);
    vkResetFences(device, 1, &f.fence);
    vkResetCommandPool(device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cmd, &bi);
    vkCmdFillBuffer(f.cmd, buf, 4096, 4096, 0xCAFEF00Du);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
    vkEndCommandBuffer(f.cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    r = vkQueueSubmit(queue, 1, &si, f.fence);
    VkResult wr = r == VK_SUCCESS ? vkWaitForFences(device, 1, &f.fence, VK_TRUE, kFenceTimeout) : r;
    plog("placed-map: GPU fill submit = %d, wait = %d; at %p: [0] 0x%08x (CPU wrote 0x11111111), [1024] 0x%08x "
         "(GPU wrote 0xcafef00d), [2047] 0x%08x -> %s", int(r), int(wr), p, w[0], w[1024], w[2047],
         w[0] == 0x11111111u && w[1024] == 0xCAFEF00Du && w[2047] == 0xCAFEF00Du ? "GPU WRITES VISIBLE AT PLACED ADDRESS"
                                                                                : "MISMATCH");
    VkMemoryUnmapInfoKHR ui{VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR};
    ui.memory = mem;
    ui.flags = g_feat.placed.memoryUnmapReserve ? VK_MEMORY_UNMAP_RESERVE_BIT_EXT : 0;
    r = pvkUnmapMemory2KHR(device, &ui);
    plog("placed-map: vkUnmapMemory2KHR(reserve %s) = %d", yn(g_feat.placed.memoryUnmapReserve), int(r));
    void* q = nullptr;
    r = vkMapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &q);
    if (r == VK_SUCCESS) {
        const uint32_t* v = static_cast<const uint32_t*>(q);
        plog("placed-map: plain vkMapMemory -> %p: [0] 0x%08x [1024] 0x%08x -> %s", q, v[0], v[1024],
             v[0] == 0x11111111u && v[1024] == 0xCAFEF00Du ? "same memory" : "DIFFERENT");
        vkUnmapMemory(device, mem);
    } else {
        plog("placed-map: plain vkMapMemory = %d", int(r));
    }
    vkDestroyBuffer(device, buf, nullptr);
    vkFreeMemory(device, mem, nullptr);
    if (g_feat.placed.memoryUnmapReserve) sceKernelMunmap(addr, size_t(req.size));
}

// RADV's ASTC decode (vk_require_astc=true, the driconf option read from the environment): a second instance
// with the option set. Last, as it initializes the PS4 winsys a second time (a second GPU address window).
void test_astc_emulation() {
    step("ASTC emulation query (second instance, vk_require_astc=true)", 30);
    setenv("vk_require_astc", "true", 1);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    // RADV's own entry points, not the WSI's: the WSI's vkCreateInstance would make this instance its current one.
    auto radv_create = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    VkInstance inst2;
    VkResult r = radv_create ? radv_create(&ici, nullptr, &inst2) : VK_ERROR_INITIALIZATION_FAILED;
    plog("astc-emu: vkCreateInstance (RADV direct) = %d", int(r));
    unsetenv("vk_require_astc");
    if (r != VK_SUCCESS) return;
    auto enumerate = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(inst2, "vkEnumeratePhysicalDevices");
    auto features = (PFN_vkGetPhysicalDeviceFeatures2)vk_icdGetInstanceProcAddr(inst2, "vkGetPhysicalDeviceFeatures2");
    auto fmt = (PFN_vkGetPhysicalDeviceFormatProperties)vk_icdGetInstanceProcAddr(
        inst2, "vkGetPhysicalDeviceFormatProperties");
    if (!enumerate || !features || !fmt) {
        plog("astc-emu: RADV entry points missing");
        return;
    }
    uint32_t n = 1;
    VkPhysicalDevice pd2;
    r = enumerate(inst2, &n, &pd2);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        plog("astc-emu: vkEnumeratePhysicalDevices = %d", int(r));
        return;
    }
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features(pd2, &f2);
    VkFormatProperties fp4{}, fp8{};
    fmt(pd2, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, &fp4);
    fmt(pd2, VK_FORMAT_ASTC_8x8_SRGB_BLOCK, &fp8);
    char a[16], b[16];
    feature_letters(a, fp4.optimalTilingFeatures);
    feature_letters(b, fp8.optimalTilingFeatures);
    plog("astc-emu: textureCompressionASTC_LDR %s; ASTC_4x4_UNORM optimal %s 0x%08x; ASTC_8x8_SRGB optimal %s 0x%08x",
         yn(f2.features.textureCompressionASTC_LDR), a, fp4.optimalTilingFeatures, b, fp8.optimalTilingFeatures);
    // (instance left alive: tearing the PS4 winsys down is not supported, ac_drm_device_deinitialize keeps it)
}

}  // namespace

int main() {
    g_t0 = now_ns();
    mkdir("/data/FFRV00001", 0777);
    plog("vkprobe " VKPROBE_VERSION " start (built " __DATE__ " " __TIME__ ")");
    pthread_t wd;
    if (pthread_create(&wd, nullptr, watchdog, nullptr) == 0)
        plog("watchdog: on (step limits as logged, %d s grace, %d s total)", kGraceS, kTotalLimitS);
    else
        plog("watchdog: pthread_create failed");
    ps4kit::set_log(wsi_log);
    // RADV's shader cache in the app's folder (MESA_SHADER_CACHE_DIR is read with getenv on the PS4).
    mkdir("/data/FFRV00001/shader-cache", 0777);
    setenv("MESA_SHADER_CACHE_DIR", "/data/FFRV00001/shader-cache", 1);

    step("VideoOut open", 15);
    plog("video_out_open = %s, handle %d", yn(ps4kit::video_out_open()), ps4kit::video_handle());

    step("vk_get_instance_proc_addr");
    gipa = ps4kit::vk_get_instance_proc_addr_fn();
    plog("vkGetInstanceProcAddr = %p", (void*)gipa);
    bool ok = gipa != nullptr;
    if (ok) {
#define LOAD(fn) fn = (PFN_##fn)gipa(nullptr, #fn);
        VK_GLOBAL_FNS(LOAD)
#undef LOAD
        ok = vkEnumerateInstanceExtensionProperties && vkCreateInstance;
    }
    ok = ok && create_instance() && log_properties();
    if (ok) {
        log_extensions();
        log_memory();
        log_queues();
        log_features();
        step("format properties");
        log_formats("fmt", false);
        ok = queue_family != UINT32_MAX && create_device();
    }
    bool presented = false;
    if (ok) ok = create_swapchain();
    if (ok) {
        uint64_t index = 0;
        step("present 120 frames (render pass clear)", 30);
        presented = run_frames("present", 120, ClearPath::RenderPass, &index);
        if (presented && pvkCmdBeginRendering && pvkCmdPipelineBarrier2 && g_feat.f13.dynamicRendering &&
            g_feat.f13.synchronization2) {
            step("present 30 frames (dynamic rendering + sync2)", 20);
            run_frames("dynrender", 30, ClearPath::DynamicRendering, &index);
        } else {
            plog("dynrender: skipped");
        }
        test_host_import();
        test_placed_map();
        step("vkDeviceWaitIdle", 10);
        plog("vkDeviceWaitIdle = %d", int(vkDeviceWaitIdle(device)));
        ps4kit::PresentStats ps = ps4kit::present_stats();
        plog("present stats (last 10 s window): %.2f flips/s, acquire wait %.2f ms/s, longest frame %.2f ms, "
             "acquire timeouts %u; vblank rate %.3f Hz", ps.flips_per_second, ps.acquire_wait_ms_per_second,
             ps.longest_frame_ms, ps.acquire_timeouts, ps4kit::vblank_rate());
    }
    if (gipa && instance) test_astc_emulation();
    plog("summary: vulkan %s, present %s", ok ? "up" : "FAILED", presented ? "ok" : "FAILED");
    g_finished.store(true);
    plog("vkprobe " VKPROBE_VERSION " done");
    return 0;
}
