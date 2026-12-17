// fsr4run: run FSR 4 (AMD's Windows DLL via our PE loader) on synthetic,
// jittered frames and score the result against a supersampled reference.
//   fsr4run <amd_fidelityfx_upscaler_vk.dll> [frames=32] [jsign=1]
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "../src/pe/pe.h"

#include "ffx_api.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

typedef ffxReturnCode_t (MSABI *PfnCreate)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnDestroy)(ffxContext*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnQuery)(ffxContext*, ffxQueryDescHeader*);
typedef ffxReturnCode_t (MSABI *PfnDispatch)(ffxContext*, const ffxDispatchDescHeader*);

static const uint32_t RW = 1715, RH = 965, OW = 2560, OH = 1440;

static MSABI void dllMessage(uint32_t type, const uint16_t* msg) {
    std::string s; for (; msg && *msg; ++msg) s += *msg < 0x80 ? (char)*msg : '?';
    printf("  [FSR %s] %s\n", type == 0 ? "ERROR" : "WARN", s.c_str());
}
static void logLine(const char* l) { printf("  [loader] %s\n", l); }

// --- the "scene": continuous image in UV space ------------------------------
static float scene(float u, float v, int ch) {
    const float PI2 = 6.28318531f;
    float base = 0.18f + 0.30f * u + 0.10f * v;
    // fine detail just above the render resolution's comfort zone
    float fine = 0.22f * sinf(PI2 * u * OW / 3.5f) * sinf(PI2 * v * OH / 4.0f);
    // hard-edged rotated stripes (aliasing magnet) in the right half
    float stripes = 0.0f;
    if (u > 0.55f) {
        float t = (u * OW * 0.956f + v * OH * 0.292f) / 9.0f;
        stripes = (t - floorf(t)) < 0.5f ? 0.35f : -0.10f;
    }
    float c = base + (u > 0.55f ? stripes : fine);
    if (ch == 1) c *= 0.9f;
    if (ch == 2) c = 0.25f + 0.5f * v;
    return c;
}

static uint16_t f2h(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000; int e = (int)((x >> 23) & 0xff) - 127 + 15; uint32_t m = x & 0x7fffff;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7c00);
    return (uint16_t)(s | (e << 10) | ((m + 0x1000) >> 13));
}
static float h2f(uint16_t h) {
    uint32_t s = (h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff, x;
    if (e == 0) x = s; else if (e == 31) x = s | 0x7f800000 | (m << 13); else x = s | ((e - 15 + 127) << 23) | (m << 13);
    float r; memcpy(&r, &x, 4); return r;
}

// --- tiny Vulkan helper ------------------------------------------------------
struct Vk {
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance inst; VkPhysicalDevice pd; VkDevice dev; VkQueue q;
    VkPhysicalDeviceMemoryProperties mem; float tsPeriod;
#define FN(n) PFN_##n n
    FN(vkCreateImage); FN(vkGetImageMemoryRequirements); FN(vkAllocateMemory); FN(vkBindImageMemory);
    FN(vkCreateBuffer); FN(vkGetBufferMemoryRequirements); FN(vkBindBufferMemory); FN(vkMapMemory);
    FN(vkCreateCommandPool); FN(vkAllocateCommandBuffers); FN(vkBeginCommandBuffer); FN(vkEndCommandBuffer);
    FN(vkCmdPipelineBarrier); FN(vkCmdCopyBufferToImage); FN(vkCmdCopyImageToBuffer); FN(vkQueueSubmit);
    FN(vkQueueWaitIdle); FN(vkResetCommandBuffer); FN(vkCreateQueryPool); FN(vkCmdResetQueryPool);
    FN(vkCmdWriteTimestamp); FN(vkGetQueryPoolResults); FN(vkGetDeviceQueue);
#undef FN
};
static uint32_t memType(Vk& vk, uint32_t bits, VkMemoryPropertyFlags f) {
    for (uint32_t i = 0; i < vk.mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (vk.mem.memoryTypes[i].propertyFlags & f) == f) return i;
    return 0;
}
struct Img { VkImage img; VkImageCreateInfo ci; };
static Img mkImg(Vk& vk, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags u) {
    Img r = {}; r.ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    r.ci.imageType = VK_IMAGE_TYPE_2D; r.ci.format = f; r.ci.extent = {w, h, 1}; r.ci.mipLevels = 1; r.ci.arrayLayers = 1;
    r.ci.samples = VK_SAMPLE_COUNT_1_BIT; r.ci.tiling = VK_IMAGE_TILING_OPTIMAL; r.ci.usage = u;
    vk.vkCreateImage(vk.dev, &r.ci, nullptr, &r.img);
    VkMemoryRequirements mr; vk.vkGetImageMemoryRequirements(vk.dev, r.img, &mr);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ma.allocationSize = mr.size;
    ma.memoryTypeIndex = memType(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory m; vk.vkAllocateMemory(vk.dev, &ma, nullptr, &m); vk.vkBindImageMemory(vk.dev, r.img, m, 0);
    return r;
}
static VkBuffer mkBuf(Vk& vk, VkDeviceSize sz, VkBufferUsageFlags u, void** map) {
    VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bc.size = sz; bc.usage = u;
    VkBuffer b; vk.vkCreateBuffer(vk.dev, &bc, nullptr, &b);
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(vk.dev, b, &mr);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ma.allocationSize = mr.size;
    ma.memoryTypeIndex = memType(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory m; vk.vkAllocateMemory(vk.dev, &ma, nullptr, &m); vk.vkBindBufferMemory(vk.dev, b, m, 0);
    vk.vkMapMemory(vk.dev, m, 0, sz, 0, map);
    return b;
}
static void barrier(Vk& vk, VkCommandBuffer cb, VkImage img, VkImageAspectFlags asp, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from; b.newLayout = to;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = {asp, 0, 1, 0, 1};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
static void copyIn(Vk& vk, VkCommandBuffer cb, VkBuffer src, VkImage img, VkImageAspectFlags asp, uint32_t w, uint32_t h) {
    VkBufferImageCopy r = {}; r.imageSubresource = {asp, 0, 0, 1}; r.imageExtent = {w, h, 1};
    vk.vkCmdCopyBufferToImage(cb, src, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}

static bool makeDevice(Vk& vk, bool bare) {
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return false;
    vk.gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    auto createInstance = (PFN_vkCreateInstance)vk.gipa(nullptr, "vkCreateInstance");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    if (createInstance(&ici, nullptr, &vk.inst) != VK_SUCCESS) return false;
#define IFN(n) auto n##_ = (PFN_##n)vk.gipa(vk.inst, #n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties); IFN(vkGetPhysicalDeviceFeatures2);
    IFN(vkEnumerateDeviceExtensionProperties); IFN(vkCreateDevice); IFN(vkGetPhysicalDeviceMemoryProperties);
    IFN(vkGetDeviceProcAddr);
    uint32_t n = 0; vkEnumeratePhysicalDevices_(vk.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices_(vk.inst, &n, pds.data());
    vk.pd = VK_NULL_HANDLE;
    for (auto p : pds) {
        VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties_(p, &pr);
        if (!vk.pd || pr.vendorID == 0x1002) { vk.pd = p; vk.tsPeriod = pr.limits.timestampPeriod; }
    }
    VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties_(vk.pd, &pr);
    printf("GPU: %s\n", pr.deviceName);
    vkGetPhysicalDeviceMemoryProperties_(vk.pd, &vk.mem);

    VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceVulkan13Features v13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
    VkPhysicalDeviceVulkan11Features v11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12};
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties_(vk.pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> av(ne); vkEnumerateDeviceExtensionProperties_(vk.pd, nullptr, &ne, av.data());
    auto has = [&](const char* e) { for (auto& a : av) if (!strcmp(a.extensionName, e)) return true; return false; };
    std::vector<const char*> exts;
    void** tail = &v13.pNext;
    if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) { exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME); *tail = &cm; tail = &cm.pNext; }
    if (has(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) { exts.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME); *tail = &f8; tail = &f8.pNext; }
    if (has(VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) exts.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    VkPhysicalDeviceFeatures2 feats = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11};
    vkGetPhysicalDeviceFeatures2_(vk.pd, &feats);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &feats};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)exts.size(); dci.ppEnabledExtensionNames = exts.data();
    if (bare) {   // like a game that knows nothing about FSR 4: no extensions, no feature chain
        dci.pNext = nullptr; dci.enabledExtensionCount = 0; dci.ppEnabledExtensionNames = nullptr;
        printf("device: BARE (no extra extensions/features requested)\n");
    }
    if (vkCreateDevice_(vk.pd, &dci, nullptr, &vk.dev) != VK_SUCCESS) return false;
#define DFN(n) vk.n = (PFN_##n)vkGetDeviceProcAddr_(vk.dev, #n)
    DFN(vkCreateImage); DFN(vkGetImageMemoryRequirements); DFN(vkAllocateMemory); DFN(vkBindImageMemory);
    DFN(vkCreateBuffer); DFN(vkGetBufferMemoryRequirements); DFN(vkBindBufferMemory); DFN(vkMapMemory);
    DFN(vkCreateCommandPool); DFN(vkAllocateCommandBuffers); DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer);
    DFN(vkCmdPipelineBarrier); DFN(vkCmdCopyBufferToImage); DFN(vkCmdCopyImageToBuffer); DFN(vkQueueSubmit);
    DFN(vkQueueWaitIdle); DFN(vkResetCommandBuffer); DFN(vkCreateQueryPool); DFN(vkCmdResetQueryPool);
    DFN(vkCmdWriteTimestamp); DFN(vkGetQueryPoolResults); DFN(vkGetDeviceQueue);
    vk.vkGetDeviceQueue(vk.dev, 0, 0, &vk.q);
    return true;
}

static FfxApiResource res(const Img& im, uint32_t state) {
    return ffxApiGetResourceVK((void*)im.img, ffxApiGetImageResourceDescriptionVK(im.img, im.ci, 0), state);
}

static double psnr(const std::vector<float>& a, const std::vector<float>& b) {   // RGB, interior only
    double se = 0; size_t n = 0;
    for (uint32_t y = 16; y < OH - 16; ++y) for (uint32_t x = 16; x < OW - 16; ++x) for (int c = 0; c < 3; ++c) {
        size_t i = ((size_t)y * OW + x) * 4 + c;
        double d = std::min(1.0, std::max(0.0, (double)a[i])) - std::min(1.0, std::max(0.0, (double)b[i]));
        se += d * d; ++n;
    }
    return 10.0 * log10(1.0 / (se / n + 1e-12));
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: %s <dll> [frames] [jsign] [bare]\n", argv[0]); return 2; }
    bool bare = argc > 4 && !strcmp(argv[4], "bare");
    int frames = argc > 2 ? atoi(argv[2]) : 32;
    float jsign = argc > 3 ? (float)atof(argv[3]) : 1.0f;
    setvbuf(stdout, nullptr, _IONBF, 0);
    pe::setLogger(logLine);

    std::string err;
    pe::Module* m = pe::load(argv[1], err);
    if (!m) { printf("LOAD FAILED: %s\n", err.c_str()); return 1; }
    auto create = (PfnCreate)pe::getExport(m, "ffxCreateContext");
    auto destroy = (PfnDestroy)pe::getExport(m, "ffxDestroyContext");
    auto query = (PfnQuery)pe::getExport(m, "ffxQuery");
    auto dispatch = (PfnDispatch)pe::getExport(m, "ffxDispatch");

    Vk vk = {};
    if (!makeDevice(vk, bare)) { printf("Vulkan device setup failed\n"); return 1; }

    // FSR context, built like the game integration will
    ffxCreateBackendVKDesc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    be.deviceContext = {vk.dev, vk.pd, (PFN_vkGetDeviceProcAddr)pe::vkGetDeviceProcAddrWrapper()};
    ffxCreateContextDescUpscaleVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.header.pNext = &be.header;
    ver.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale up = {};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &ver.header;
    up.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    up.maxRenderSize = {RW, RH};
    up.maxUpscaleSize = {OW, OH};
    up.fpMessage = (ffxApiMessage)&dllMessage;
    ffxContext ctx = nullptr;
    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = create(&ctx, &up.header, nullptr), { printf("create escaped\n"); return 1; });
    ffxQueryGetProviderVersion pv = {}; pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    PE_GUARDED(query(&ctx, &pv.header), {});
    printf("context: rc=%u provider=%s\n", r, pv.versionName ? pv.versionName : "?");
    if (r != FFX_API_RETURN_OK) return 1;

    int32_t phases = 0;
    ffxQueryDescUpscaleGetJitterPhaseCount jpc = {}; jpc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    jpc.renderWidth = RW; jpc.displayWidth = OW; jpc.pOutPhaseCount = &phases;
    PE_GUARDED(query(&ctx, &jpc.header), {});
    printf("jitter phases: %d, frames: %d, jitter sign: %+.0f\n", phases, frames, jsign);

    // Resources (same formats/usages BeamNG hands to "DLSS")
    const VkImageUsageFlags RD = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    Img color = mkImg(vk, RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT, RD);
    Img depth = mkImg(vk, RW, RH, VK_FORMAT_D32_SFLOAT, RD | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    Img mv = mkImg(vk, RW, RH, VK_FORMAT_R16G16_SFLOAT, RD);
    Img expo = mkImg(vk, 1, 1, VK_FORMAT_R32_SFLOAT, RD);
    Img out = mkImg(vk, OW, OH, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    void *colorMap, *depthMap, *mvMap, *expoMap, *readMap;
    VkBuffer colorUp = mkBuf(vk, (VkDeviceSize)RW * RH * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &colorMap);
    VkBuffer depthUp = mkBuf(vk, (VkDeviceSize)RW * RH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &depthMap);
    VkBuffer mvUp = mkBuf(vk, (VkDeviceSize)RW * RH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &mvMap);
    VkBuffer expoUp = mkBuf(vk, 256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &expoMap);
    VkBuffer readBuf = mkBuf(vk, (VkDeviceSize)OW * OH * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readMap);
    for (size_t i = 0; i < (size_t)RW * RH; ++i) ((float*)depthMap)[i] = 0.5f;
    memset(mvMap, 0, (size_t)RW * RH * 4);           // static scene
    *(float*)expoMap = 1.0f;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool; vk.vkCreateCommandPool(vk.dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo cba = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cba.commandPool = pool; cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cba.commandBufferCount = 1;
    VkCommandBuffer cb; vk.vkAllocateCommandBuffers(vk.dev, &cba, &cb);
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qpi.queryType = VK_QUERY_TYPE_TIMESTAMP; qpi.queryCount = 2;
    VkQueryPool qp; vk.vkCreateQueryPool(vk.dev, &qpi, nullptr, &qp);

    std::vector<double> gpuMs;
    for (int f = 0; f < frames; ++f) {
        float jx = 0, jy = 0;
        ffxQueryDescUpscaleGetJitterOffset jo = {}; jo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
        jo.index = f; jo.phaseCount = phases; jo.pOutX = &jx; jo.pOutY = &jy;
        PE_GUARDED(query(&ctx, &jo.header), {});
        // "render": point-sample the scene at the jittered pixel centres
        uint16_t* px = (uint16_t*)colorMap;
        for (uint32_t y = 0; y < RH; ++y) for (uint32_t x = 0; x < RW; ++x) {
            float u = (x + 0.5f - jsign * jx) / RW, v = (y + 0.5f - jsign * jy) / RH;
            uint16_t* p4 = px + ((size_t)y * RW + x) * 4;
            for (int c = 0; c < 3; ++c) p4[c] = f2h(scene(u, v, c));
            p4[3] = f2h(1.0f);
        }

        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vk.vkResetCommandBuffer(cb, 0);
        vk.vkBeginCommandBuffer(cb, &bi);
        VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier(vk, cb, color.img, VK_IMAGE_ASPECT_COLOR_BIT, f ? ro : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copyIn(vk, cb, colorUp, color.img, VK_IMAGE_ASPECT_COLOR_BIT, RW, RH);
        barrier(vk, cb, color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
        if (f == 0) {
            barrier(vk, cb, depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            copyIn(vk, cb, depthUp, depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, RW, RH);
            barrier(vk, cb, depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
            barrier(vk, cb, mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            copyIn(vk, cb, mvUp, mv.img, VK_IMAGE_ASPECT_COLOR_BIT, RW, RH);
            barrier(vk, cb, mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
            barrier(vk, cb, expo.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            copyIn(vk, cb, expoUp, expo.img, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
            barrier(vk, cb, expo.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
            barrier(vk, cb, out.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        vk.vkCmdResetQueryPool(cb, qp, 0, 2);
        vk.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);

        ffxDispatchDescUpscale d = {};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = cb;
        d.color = res(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.depth = res(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.motionVectors = res(mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.exposure = res(expo, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        d.output = res(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        d.jitterOffset = {jx, jy};
        d.motionVectorScale = {(float)RW, (float)RH};
        d.renderSize = {RW, RH};
        d.upscaleSize = {OW, OH};
        d.frameTimeDelta = 16.6f;
        d.preExposure = 1.0f;
        d.reset = (f == 0);
        d.cameraNear = 0.1f;
        d.cameraFar = 1000.0f;
        d.cameraFovAngleVertical = 1.0f;
        d.viewSpaceToMetersFactor = 1.0f;
        r = FFX_API_RETURN_ERROR;
        PE_GUARDED(r = dispatch(&ctx, &d.header), { printf("dispatch escaped\n"); return 1; });
        if (r != FFX_API_RETURN_OK) { printf("dispatch frame %d -> rc %u\n", f, r); return 1; }

        vk.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
        if (f == frames - 1) {
            barrier(vk, cb, out.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy rr = {}; rr.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; rr.imageExtent = {OW, OH, 1};
            vk.vkCmdCopyImageToBuffer(cb, out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuf, 1, &rr);
        }
        vk.vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        if (vk.vkQueueSubmit(vk.q, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vk.vkQueueWaitIdle(vk.q) != VK_SUCCESS) {
            printf("GPU submit/wait failed at frame %d (device lost?)\n", f); return 1;
        }
        uint64_t ts[2] = {};
        if (vk.vkGetQueryPoolResults(vk.dev, qp, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            gpuMs.push_back((ts[1] - ts[0]) * vk.tsPeriod / 1e6);
    }

    // Score
    std::vector<float> fsr((size_t)OW * OH * 4), ref((size_t)OW * OH * 4), bil((size_t)OW * OH * 4);
    const uint16_t* o = (const uint16_t*)readMap;
    size_t bad = 0; float mn = 1e9f, mx = -1e9f;
    for (size_t i = 0; i < fsr.size(); ++i) { fsr[i] = h2f(o[i]); if (!std::isfinite(fsr[i])) ++bad; else { mn = std::min(mn, fsr[i]); mx = std::max(mx, fsr[i]); } }
    for (uint32_t y = 0; y < OH; ++y) for (uint32_t x = 0; x < OW; ++x) for (int c = 0; c < 3; ++c) {
        double s = 0;   // 4x4 supersampled ground truth
        for (int sy = 0; sy < 4; ++sy) for (int sx = 0; sx < 4; ++sx)
            s += scene((x + (sx + 0.5f) / 4) / OW, (y + (sy + 0.5f) / 4) / OH, c);
        ref[((size_t)y * OW + x) * 4 + c] = (float)(s / 16);
        // baseline: bilinear stretch of an unjittered render
        float fx = (x + 0.5f) * RW / OW - 0.5f, fy = (y + 0.5f) * RH / OH - 0.5f;
        int x0 = (int)floorf(fx), y0 = (int)floorf(fy); float ax = fx - x0, ay = fy - y0;
        auto at = [&](int xx, int yy) { xx = std::min(std::max(xx, 0), (int)RW - 1); yy = std::min(std::max(yy, 0), (int)RH - 1);
                                        return scene((xx + 0.5f) / RW, (yy + 0.5f) / RH, c); };
        bil[((size_t)y * OW + x) * 4 + c] = (1 - ay) * ((1 - ax) * at(x0, y0) + ax * at(x0 + 1, y0)) + ay * ((1 - ax) * at(x0, y0 + 1) + ax * at(x0 + 1, y0 + 1));
    }
    double avgMs = 0; for (size_t i = gpuMs.size() / 2; i < gpuMs.size(); ++i) avgMs += gpuMs[i];
    if (gpuMs.size() > 1) avgMs /= (gpuMs.size() - gpuMs.size() / 2);
    printf("output: non-finite=%zu, range [%.3f .. %.3f]\n", bad, mn, mx);
    printf("PSNR vs supersampled reference:  FSR = %.2f dB   bilinear = %.2f dB\n", psnr(fsr, ref), psnr(bil, ref));
    printf("FSR GPU time per frame (2nd half avg): %.3f ms\n", avgMs);

    // quick look: dump a 512x288 crop of FSR output and reference as PPM
    auto dump = [&](const char* name, const std::vector<float>& img) {
        FILE* fp = fopen(name, "wb"); if (!fp) return;
        uint32_t cx = 1280, cy = 600, cw = 512, ch = 288;
        fprintf(fp, "P6 %u %u 255\n", cw * 2, ch * 2);
        for (uint32_t y = 0; y < ch * 2; ++y) for (uint32_t x = 0; x < cw * 2; ++x) for (int c = 0; c < 3; ++c) {
            float v = img[((size_t)(cy + y / 2) * OW + cx + x / 2) * 4 + c];
            fputc((int)(std::min(1.0f, std::max(0.0f, v)) * 255.0f + 0.5f), fp);
        }
        fclose(fp);
    };
    dump("fsr4run_fsr.ppm", fsr); dump("fsr4run_ref.ppm", ref); dump("fsr4run_bilinear.ppm", bil);

    PE_GUARDED(destroy(&ctx, nullptr), {});
    printf("RUN OK\n");
    return 0;
}
