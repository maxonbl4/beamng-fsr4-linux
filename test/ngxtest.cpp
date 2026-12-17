// ngxtest: drive the fake NGX core exactly like BeamNG does (same formats,
// flags and parameters), on a real GPU, and score the upscaled output.
//   ngxtest [frames=32]      (needs LD_LIBRARY_PATH=build, FSR4NGX_DLL=...)
// Scene/jitter: point-sampled analytic image with a Halton(2,3) jitter that is
// reported as DLSS "Jitter.Offset" (sample = pixel centre - jitter).
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

static const uint32_t RW = 1715, RH = 965, OW = 2560, OH = 1440;

// ---- NGX side (our own declarations of the interface) ----------------------
struct ID3D11Resource; struct ID3D12Resource;
typedef unsigned int R;
struct P {   // NVSDK_NGX_Parameter vtable order
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual R Get(const char*, unsigned long long*) const = 0;
    virtual R Get(const char*, float*) const = 0;
    virtual R Get(const char*, double*) const = 0;
    virtual R Get(const char*, unsigned int*) const = 0;
    virtual R Get(const char*, int*) const = 0;
    virtual R Get(const char*, ID3D11Resource**) const = 0;
    virtual R Get(const char*, ID3D12Resource**) const = 0;
    virtual R Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};
struct NgxView { VkImageView view; VkImage image; VkImageSubresourceRange sub; VkFormat fmt; uint32_t w, h; };
struct NgxRes { union { NgxView img; struct { VkBuffer b; uint32_t sz; } buf; } r; int32_t type; bool rw; };
struct H;

// ---- scene / half floats (same as fsr4run) ----------------------------------
static float scene(float u, float v, int ch) {
    const float PI2 = 6.28318531f;
    float base = 0.18f + 0.30f * u + 0.10f * v;
    float fine = 0.22f * sinf(PI2 * u * OW / 3.5f) * sinf(PI2 * v * OH / 4.0f);
    float stripes = 0.0f;
    if (u > 0.55f) { float t = (u * OW * 0.956f + v * OH * 0.292f) / 9.0f; stripes = (t - floorf(t)) < 0.5f ? 0.35f : -0.10f; }
    float c = base + (u > 0.55f ? stripes : fine);
    if (ch == 1) c *= 0.9f;
    if (ch == 2) c = 0.25f + 0.5f * v;
    return c;
}
static uint16_t f2h(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000; int e = (int)((x >> 23) & 0xff) - 127 + 15; uint32_t m = x & 0x7fffff;
    if (e <= 0) return (uint16_t)s; if (e >= 31) return (uint16_t)(s | 0x7c00);
    return (uint16_t)(s | (e << 10) | ((m + 0x1000) >> 13));
}
static float h2f(uint16_t h) {
    uint32_t s = (h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff, x;
    if (e == 0) x = s; else if (e == 31) x = s | 0x7f800000 | (m << 13); else x = s | ((e - 15 + 127) << 23) | (m << 13);
    float r; memcpy(&r, &x, 4); return r;
}
static float halton(int i, int b) { float f = 1, r = 0; while (i > 0) { f /= b; r += f * (i % b); i /= b; } return r; }

// ---- Vulkan ------------------------------------------------------------------
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst; static VkPhysicalDevice pd; static VkDevice dev; static VkQueue q;
static VkPhysicalDeviceMemoryProperties memProps;
#define DECL(n) static PFN_##n n
DECL(vkCreateImage); DECL(vkGetImageMemoryRequirements); DECL(vkAllocateMemory); DECL(vkBindImageMemory);
DECL(vkCreateImageView); DECL(vkCreateBuffer); DECL(vkGetBufferMemoryRequirements); DECL(vkBindBufferMemory);
DECL(vkMapMemory); DECL(vkCreateCommandPool); DECL(vkAllocateCommandBuffers); DECL(vkBeginCommandBuffer);
DECL(vkEndCommandBuffer); DECL(vkResetCommandBuffer); DECL(vkCmdPipelineBarrier); DECL(vkCmdCopyBufferToImage);
DECL(vkCmdCopyImageToBuffer); DECL(vkQueueSubmit); DECL(vkQueueWaitIdle); DECL(vkGetDeviceQueue);

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags f) {
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & f) == f) return i;
    return 0;
}
struct Img { VkImage img; VkImageView view; VkFormat fmt; uint32_t w, h; VkImageAspectFlags asp; };
static Img mkImg(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags u, VkImageAspectFlags asp) {
    Img r = {}; r.fmt = f; r.w = w; r.h = h; r.asp = asp;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent = {w, h, 1}; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = u;
    vkCreateImage(dev, &ci, nullptr, &r.img);
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, r.img, &mr);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ma.allocationSize = mr.size;
    ma.memoryTypeIndex = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory m; vkAllocateMemory(dev, &ma, nullptr, &m); vkBindImageMemory(dev, r.img, m, 0);
    VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vc.image = r.img; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = f; vc.subresourceRange = {asp, 0, 1, 0, 1};
    vkCreateImageView(dev, &vc, nullptr, &r.view);
    return r;
}
static VkBuffer mkBuf(VkDeviceSize sz, VkBufferUsageFlags u, void** map) {
    VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bc.size = sz; bc.usage = u;
    VkBuffer b; vkCreateBuffer(dev, &bc, nullptr, &b);
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ma.allocationSize = mr.size;
    ma.memoryTypeIndex = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory m; vkAllocateMemory(dev, &ma, nullptr, &m); vkBindBufferMemory(dev, b, m, 0);
    vkMapMemory(dev, m, 0, sz, 0, map);
    return b;
}
static void barrier(VkCommandBuffer cb, const Img& im, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from; b.newLayout = to;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.img; b.subresourceRange = {im.asp == VK_IMAGE_ASPECT_DEPTH_BIT && im.fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ?
                                            (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : im.asp, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
static void copyIn(VkCommandBuffer cb, VkBuffer src, const Img& im) {
    VkBufferImageCopy r = {}; r.imageSubresource = {im.asp, 0, 0, 1}; r.imageExtent = {im.w, im.h, 1};
    vkCmdCopyBufferToImage(cb, src, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}
static NgxRes ngxRes(const Img& im, bool rw) {
    NgxRes r = {}; r.r.img = {im.view, im.img, {im.asp, 0, 1, 0, 1}, im.fmt, im.w, im.h}; r.type = 0; r.rw = rw; return r;
}

static bool makeDevice() {
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return false;
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    auto createInstance = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    if (createInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    auto enumPd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    auto props = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    auto memp = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    auto createDevice = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    uint32_t n = 0; enumPd(inst, &n, nullptr); std::vector<VkPhysicalDevice> pds(n); enumPd(inst, &n, pds.data());
    for (auto p : pds) { VkPhysicalDeviceProperties pr; props(p, &pr); if (!pd || pr.vendorID == 0x1002) pd = p; }
    VkPhysicalDeviceProperties pr; props(pd, &pr); printf("GPU: %s\n", pr.deviceName);
    memp(pd, &memProps);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};   // like a game: nothing FSR-specific
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    if (createDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) return false;
#define LD(n) n = (PFN_##n)gdpa(dev, #n)
    LD(vkCreateImage); LD(vkGetImageMemoryRequirements); LD(vkAllocateMemory); LD(vkBindImageMemory);
    LD(vkCreateImageView); LD(vkCreateBuffer); LD(vkGetBufferMemoryRequirements); LD(vkBindBufferMemory);
    LD(vkMapMemory); LD(vkCreateCommandPool); LD(vkAllocateCommandBuffers); LD(vkBeginCommandBuffer);
    LD(vkEndCommandBuffer); LD(vkResetCommandBuffer); LD(vkCmdPipelineBarrier); LD(vkCmdCopyBufferToImage);
    LD(vkCmdCopyImageToBuffer); LD(vkQueueSubmit); LD(vkQueueWaitIdle); LD(vkGetDeviceQueue);
    vkGetDeviceQueue(dev, 0, 0, &q);
    return true;
}

static double psnr(const std::vector<float>& a, const std::vector<float>& b) {
    double se = 0; size_t n = 0;
    for (uint32_t y = 16; y < OH - 16; ++y) for (uint32_t x = 16; x < OW - 16; ++x) for (int c = 0; c < 3; ++c) {
        size_t i = ((size_t)y * OW + x) * 4 + c;
        double d = std::min(1.0, std::max(0.0, (double)a[i])) - std::min(1.0, std::max(0.0, (double)b[i]));
        se += d * d; ++n;
    }
    return 10.0 * log10(1.0 / (se / n + 1e-12));
}

int main(int argc, char** argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 32;
    setvbuf(stdout, nullptr, _IONBF, 0);
    void* core = dlopen("libnvidia-ngx.so.1", RTLD_NOW);
    if (!core) { printf("cannot load core: %s\n", dlerror()); return 1; }
    auto Init = (R(*)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                      PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int, const void*))dlsym(core, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext");
    auto Alloc = (R(*)(P**))dlsym(core, "NVSDK_NGX_VULKAN_AllocateParameters");
    auto Create = (R(*)(VkCommandBuffer, int, P*, H**))dlsym(core, "NVSDK_NGX_VULKAN_CreateFeature");
    auto Eval = (R(*)(VkCommandBuffer, const H*, const P*, void*))dlsym(core, "NVSDK_NGX_VULKAN_EvaluateFeature");
    auto Release = (R(*)(H*))dlsym(core, "NVSDK_NGX_VULKAN_ReleaseFeature");
    if (!Init || !Alloc || !Create || !Eval || !Release) { printf("core exports missing\n"); return 1; }
    if (!makeDevice()) { printf("Vulkan setup failed\n"); return 1; }

    // BeamNG: Init_ProjectID_Ext with null proc addrs
    if (Init("6b0a5e2f-9c41-4d7e-8a3b-1f2c4d5e6a70", 0, "1.0", L".", inst, pd, dev, nullptr, nullptr, 0x15, nullptr) != 1) { printf("Init failed\n"); return 1; }

    const VkImageUsageFlags RD = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    Img color = mkImg(RW, RH, VK_FORMAT_R16G16B16A16_SFLOAT, RD, VK_IMAGE_ASPECT_COLOR_BIT);
    Img depth = mkImg(RW, RH, VK_FORMAT_D32_SFLOAT_S8_UINT, RD | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    Img mv = mkImg(RW, RH, VK_FORMAT_R16G16_SFLOAT, RD, VK_IMAGE_ASPECT_COLOR_BIT);
    Img expo = mkImg(1, 1, VK_FORMAT_R32_SFLOAT, RD, VK_IMAGE_ASPECT_COLOR_BIT);
    Img mask = mkImg(RW, RH, VK_FORMAT_R8_UNORM, RD, VK_IMAGE_ASPECT_COLOR_BIT);
    Img out = mkImg(OW, OH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    void *cM, *dM, *mM, *eM, *kM, *rM;
    VkBuffer cU = mkBuf((VkDeviceSize)RW * RH * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &cM);
    VkBuffer dU = mkBuf((VkDeviceSize)RW * RH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &dM);
    VkBuffer mU = mkBuf((VkDeviceSize)RW * RH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &mM);
    VkBuffer eU = mkBuf(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &eM);
    VkBuffer kU = mkBuf((VkDeviceSize)RW * RH, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &kM);
    VkBuffer rB = mkBuf((VkDeviceSize)OW * OH * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rM);
    for (size_t i = 0; i < (size_t)RW * RH; ++i) ((float*)dM)[i] = 0.01f;   // reverse-Z: far-ish
    memset(mM, 0, (size_t)RW * RH * 4);
    memset(kM, 0, (size_t)RW * RH);
    *(float*)eM = 1.0f;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool; vkCreateCommandPool(dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo cba = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cba.commandPool = pool; cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cba.commandBufferCount = 1;
    VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cba, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    // CreateFeature with BeamNG's create parameters
    P* p = nullptr; Alloc(&p);
    p->Set("Width", RW); p->Set("Height", RH); p->Set("OutWidth", OW); p->Set("OutHeight", OH);
    p->Set("PerfQualityValue", 2); p->Set("DLSS.Feature.Create.Flags", 11); p->Set("DLSS.Enable.Output.Subrects", 0);
    p->Set("CreationNodeMask", 1u); p->Set("VisibilityNodeMask", 1u);
    vkBeginCommandBuffer(cb, &bi);
    H* h = nullptr;
    if (Create(cb, 1, p, &h) != 1) { printf("CreateFeature failed\n"); return 1; }
    vkEndCommandBuffer(cb);

    for (int f = 0; f < frames; ++f) {
        float jx = halton(f % 16 + 1, 2) - 0.5f, jy = halton(f % 16 + 1, 3) - 0.5f;
        uint16_t* px = (uint16_t*)cM;
        for (uint32_t y = 0; y < RH; ++y) for (uint32_t x = 0; x < RW; ++x) {
            float u = (x + 0.5f - jx) / RW, v = (y + 0.5f - jy) / RH;
            uint16_t* p4 = px + ((size_t)y * RW + x) * 4;
            for (int c = 0; c < 3; ++c) p4[c] = f2h(scene(u, v, c));
            p4[3] = f2h(1.0f);
        }
        vkResetCommandBuffer(cb, 0);
        vkBeginCommandBuffer(cb, &bi);
        VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier(cb, color, f ? ro : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copyIn(cb, cU, color);
        barrier(cb, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
        if (f == 0) {
            for (const Img* im : {&depth, &mv, &expo, &mask}) barrier(cb, *im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            copyIn(cb, dU, depth); copyIn(cb, mU, mv); copyIn(cb, eU, expo); copyIn(cb, kU, mask);
            for (const Img* im : {&depth, &mv, &expo, &mask}) barrier(cb, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ro);
            barrier(cb, out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        // the same parameter set BeamNG sends (resource structs live on the stack, like the game's)
        NgxRes rc = ngxRes(color, false), rd = ngxRes(depth, false), rm = ngxRes(mv, false), re = ngxRes(expo, false),
               rk = ngxRes(mask, false), ro_ = ngxRes(out, true);
        p->Set("Color", (void*)&rc); p->Set("Depth", (void*)&rd); p->Set("MotionVectors", (void*)&rm);
        p->Set("ExposureTexture", (void*)&re); p->Set("DLSS.Input.Bias.Current.Color.Mask", (void*)&rk); p->Set("Output", (void*)&ro_);
        p->Set("Jitter.Offset.X", jx); p->Set("Jitter.Offset.Y", jy);
        p->Set("MV.Scale.X", (float)RW); p->Set("MV.Scale.Y", (float)RH);
        p->Set("DLSS.Render.Subrect.Dimensions.Width", RW); p->Set("DLSS.Render.Subrect.Dimensions.Height", RH);
        p->Set("DLSS.Pre.Exposure", 1.0f); p->Set("DLSS.Exposure.Scale", 1.0f);
        p->Set("FrameTimeDeltaInMsec", 16.6f); p->Set("Reset", f == 0 ? 1 : 0); p->Set("Sharpness", 0.0f);
        if (Eval(cb, h, p, nullptr) != 1) { printf("Evaluate failed at %d\n", f); return 1; }
        if (f == frames - 1) {
            barrier(cb, out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy rr = {}; rr.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; rr.imageExtent = {OW, OH, 1};
            vkCmdCopyImageToBuffer(cb, out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rB, 1, &rr);
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(q) != VK_SUCCESS) { printf("GPU failure at frame %d\n", f); return 1; }
    }

    std::vector<float> res((size_t)OW * OH * 4), ref((size_t)OW * OH * 4);
    const uint16_t* o = (const uint16_t*)rM; size_t bad = 0;
    for (size_t i = 0; i < res.size(); ++i) { res[i] = h2f(o[i]); if (!std::isfinite(res[i])) ++bad; }
    for (uint32_t y = 0; y < OH; ++y) for (uint32_t x = 0; x < OW; ++x) for (int c = 0; c < 3; ++c) {
        double s = 0;
        for (int sy = 0; sy < 4; ++sy) for (int sx = 0; sx < 4; ++sx) s += scene((x + (sx + 0.5f) / 4) / OW, (y + (sy + 0.5f) / 4) / OH, c);
        ref[((size_t)y * OW + x) * 4 + c] = (float)(s / 16);
    }
    printf("ngxtest: %d frames through the NGX core, non-finite=%zu, PSNR vs reference = %.2f dB\n", frames, bad, psnr(res, ref));
    Release(h);
    printf("NGXTEST OK\n");
    return 0;
}
