// fsr4probe: does AMD's FSR Vulkan DLL run inside a native Linux process?
//   fsr4probe <amd_fidelityfx_upscaler_vk.dll>          load + list versions
//   fsr4probe <dll> --gpu                                + create an upscale
//                                                         context on the GPU
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "../src/pe/pe.h"

#include "ffx_api.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

typedef ffxReturnCode_t (MSABI *PfnCreate)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnDestroy)(ffxContext*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnQuery)(ffxContext*, ffxQueryDescHeader*);
typedef ffxReturnCode_t (MSABI *PfnConfigure)(ffxContext*, const ffxConfigureDescHeader*);

static std::string w2u(const uint16_t* s) {
    std::string o; if (!s) return o;
    for (; *s; ++s) o += (*s < 0x80) ? (char)*s : '?';
    return o;
}
static MSABI void dllMessage(uint32_t type, const uint16_t* msg) {
    printf("  [FSR %s] %s\n", type == 0 ? "ERROR" : "WARN", w2u(msg).c_str());
}
static void logLine(const char* l) { printf("  [loader] %s\n", l); }

static const char* rc(ffxReturnCode_t r) {
    static const char* n[] = {"OK", "ERROR", "UNKNOWN_DESCTYPE", "RUNTIME_ERROR", "NO_PROVIDER", "ERROR_MEMORY", "ERROR_PARAMETER", "NO_SUPPORT_NEW_DESCTYPE"};
    return r < 8 ? n[r] : "?";
}

static void listVersions(PfnQuery query, void* device) {
    uint64_t count = 0;
    ffxQueryDescGetVersions q = {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = device;
    q.outputCount = &count;
    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = query(nullptr, &q.header), { printf("  query escaped\n"); return; });
    printf("GetVersions(count) -> %s, %llu version(s)\n", rc(r), (unsigned long long)count);
    if (r != FFX_API_RETURN_OK || !count) return;
    std::vector<uint64_t> ids(count);
    std::vector<const char*> names(count);
    q.versionIds = ids.data();
    q.versionNames = names.data();
    PE_GUARDED(r = query(nullptr, &q.header), { printf("  query escaped\n"); return; });
    for (uint64_t i = 0; i < count; ++i)
        printf("  version[%llu] id=0x%llx name=%s\n", (unsigned long long)i, (unsigned long long)ids[i], names[i] ? names[i] : "?");
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: %s <amd_fidelityfx_upscaler_vk.dll> [--gpu]\n", argv[0]); return 2; }
    bool gpu = argc > 2 && !strcmp(argv[2], "--gpu");
    setvbuf(stdout, nullptr, _IONBF, 0);
    pe::setLogger(logLine);

    std::string err;
    pe::Module* m = pe::load(argv[1], err);
    if (!m) { printf("LOAD FAILED: %s\n", err.c_str()); return 1; }
    printf("DLL loaded and initialized\n");

    auto create = (PfnCreate)pe::getExport(m, "ffxCreateContext");
    auto destroy = (PfnDestroy)pe::getExport(m, "ffxDestroyContext");
    auto query = (PfnQuery)pe::getExport(m, "ffxQuery");
    auto configure = (PfnConfigure)pe::getExport(m, "ffxConfigure");
    if (!create || !destroy || !query || !configure) { printf("missing exports\n"); return 1; }

    ffxConfigureDescGlobalDebug dbg = {};
    dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    dbg.fpMessage = (ffxApiMessage)&dllMessage;
    dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE;
    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = configure(nullptr, &dbg.header), { printf("configure escaped\n"); });
    printf("Configure(global debug) -> %s\n", rc(r));

    listVersions(query, nullptr);
    if (!gpu) { printf("PROBE OK (load + query)\n"); return 0; }

    // ---- real Vulkan device ----
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("no libvulkan\n"); return 1; }
    auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    auto vkCreateInstance_ = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    VkInstance inst;
    if (vkCreateInstance_(&ici, nullptr, &inst) != VK_SUCCESS) { printf("vkCreateInstance failed\n"); return 1; }
#define IFN(n) auto n##_ = (PFN_##n)gipa(inst, #n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties2); IFN(vkGetPhysicalDeviceFeatures2);
    IFN(vkEnumerateDeviceExtensionProperties); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
    uint32_t n = 0; vkEnumeratePhysicalDevices_(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices_(inst, &n, pds.data());
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    for (auto p : pds) {   // prefer a discrete AMD GPU, else the first device
        VkPhysicalDeviceDriverProperties drv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 pr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        vkGetPhysicalDeviceProperties2_(p, &pr);
        printf("GPU: %s (vendor 0x%04x, device 0x%04x, driver %s %s)\n", pr.properties.deviceName,
               pr.properties.vendorID, pr.properties.deviceID, drv.driverName, drv.driverInfo);
        if (!pd || pr.properties.vendorID == 0x1002) pd = p;
    }

    // Enable every feature the device supports in the structs FSR cares about
    VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceVulkan13Features v13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features v11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    std::vector<const char*> exts;
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties_(pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> avail(ne); vkEnumerateDeviceExtensionProperties_(pd, nullptr, &ne, avail.data());
    auto has = [&](const char* e) { for (auto& a : avail) if (!strcmp(a.extensionName, e)) return true; return false; };
    void* chain = &v11;
    v11.pNext = &v12; v12.pNext = &v13;
    void** tail = &v13.pNext;
    if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) { exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME); *tail = &cm; tail = &cm.pNext; }
    if (has(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) { exts.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME); *tail = &f8; tail = &f8.pNext; }
    if (has(VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) exts.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    VkPhysicalDeviceFeatures2 feats = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, chain};
    vkGetPhysicalDeviceFeatures2_(pd, &feats);
    printf("features: coopMatrix=%u float8=%u float8CoopMat=%u float16=%u int8=%u\n",
           cm.cooperativeMatrix, f8.shaderFloat8, f8.shaderFloat8CooperativeMatrix, v12.shaderFloat16, v12.shaderInt8);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &feats};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)exts.size(); dci.ppEnabledExtensionNames = exts.data();
    VkDevice dev;
    VkResult vr = vkCreateDevice_(pd, &dci, nullptr, &dev);
    if (vr != VK_SUCCESS) { printf("vkCreateDevice failed %d\n", vr); return 1; }
    printf("device created (%zu extra extensions)\n", exts.size());

    VkDeviceContext dc = {dev, pd, (PFN_vkGetDeviceProcAddr)pe::vkGetDeviceProcAddrWrapper()};
    listVersions(query, &dc);

    ffxCreateBackendVKDesc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    be.deviceContext = dc;
    ffxCreateContextDescUpscale up = {};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &be.header;
    up.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
    up.maxRenderSize = {1715, 965};
    up.maxUpscaleSize = {2560, 1440};
    up.fpMessage = (ffxApiMessage)&dllMessage;
    ffxContext ctx = nullptr;
    r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = create(&ctx, &up.header, nullptr), { printf("create escaped\n"); return 1; });
    printf("CreateContext(upscale 1715x965 -> 2560x1440) -> %s, ctx=%p\n", rc(r), ctx);
    if (r != FFX_API_RETURN_OK) return 1;

    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    PE_GUARDED(r = query(&ctx, &pv.header), { printf("provider query escaped\n"); });
    printf("Provider in use: %s (id 0x%llx) -> %s\n", pv.versionName ? pv.versionName : "?", (unsigned long long)pv.versionId, rc(r));

    PE_GUARDED(r = destroy(&ctx, nullptr), { printf("destroy escaped\n"); });
    printf("DestroyContext -> %s\n", rc(r));
    printf("PROBE OK (gpu)\n");
    return 0;
}
