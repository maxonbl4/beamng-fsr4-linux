// VK_LAYER_FSR4NGX_features
//
// A tiny Vulkan layer for the game process. When the game creates its
// VkDevice, it adds what FSR 4 needs on top of whatever the game asked for:
//   - VK_KHR_cooperative_matrix + cooperativeMatrix
//   - VK_EXT_shader_float8      + shaderFloat8, shaderFloat8CooperativeMatrix
//   - float16/int8/8- and 16-bit storage, memory model, subgroup size control,
//     integer dot product, maintenance4, shaderInt16
// Only features the GPU actually supports are enabled. Feature structs the
// game already chains are edited in place (and restored afterwards); missing
// ones are appended. Nothing else is intercepted.
//
// Env: FSR4LAYER_LOG (default: FSR4NGX_LOG, else ~/.local/share/fsr4-ngx/layer.log)
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define LAYER_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

// --------------------------------------------------------------------------
std::mutex g_logMtx;
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    static FILE* f = nullptr;
    if (!f) {
        const char* p = getenv("FSR4LAYER_LOG");
        if (!p) p = getenv("FSR4NGX_LOG");
        std::string path = p ? p : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.local/share/fsr4-ngx/layer.log";
        f = fopen(path.c_str(), "a");
    }
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (f) { fprintf(f, "[fsr4-layer] %s\n", buf); fflush(f); }
    fprintf(stderr, "[fsr4-layer] %s\n", buf);
}

void* key(const void* dispatchable) { return *(void* const*)dispatchable; }

struct InstanceData {
    VkInstance instance;
    uint32_t appApi;
    PFN_vkGetInstanceProcAddr nextGipa;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
};
struct DeviceData {
    PFN_vkGetDeviceProcAddr nextGdpa;
    PFN_vkDestroyDevice DestroyDevice;
};
std::mutex g_mtx;
std::unordered_map<void*, InstanceData> g_instances;
std::unordered_map<void*, DeviceData> g_devices;

// --------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out) {
    VkLayerInstanceCreateInfo* link = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo*)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr nextGipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto create = (PFN_vkCreateInstance)nextGipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS) return r;
    InstanceData d = {};
    d.instance = *out;
    d.appApi = (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion) ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    d.nextGipa = nextGipa;
    d.DestroyInstance = (PFN_vkDestroyInstance)nextGipa(*out, "vkDestroyInstance");
    d.EnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)nextGipa(*out, "vkEnumerateDeviceExtensionProperties");
    d.GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)nextGipa(*out, "vkGetPhysicalDeviceProperties");
    d.GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)nextGipa(*out, "vkGetPhysicalDeviceFeatures2");
    if (!d.GetPhysicalDeviceFeatures2)
        d.GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)nextGipa(*out, "vkGetPhysicalDeviceFeatures2KHR");
    std::lock_guard<std::mutex> lk(g_mtx);
    g_instances[key(*out)] = d;
    logf("instance created (app API %u.%u)", VK_API_VERSION_MAJOR(d.appApi), VK_API_VERSION_MINOR(d.appApi));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance inst, const VkAllocationCallbacks* alloc) {
    PFN_vkDestroyInstance fn;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_instances.find(key(inst));
        if (it == g_instances.end()) return;
        fn = it->second.DestroyInstance;
        g_instances.erase(it);
    }
    fn(inst, alloc);
}

// --- device creation: the actual job ----------------------------------------
struct Patcher {
    std::vector<std::pair<VkBool32*, VkBool32>> saved;   // restore list
    std::vector<std::string> notes;
    void set(VkBool32* field, VkBool32 supported, const char* name) {
        if (!supported || *field) return;
        saved.push_back({field, *field});
        *field = VK_TRUE;
        notes.push_back(name);
    }
    void restore() { for (auto& s : saved) *s.first = s.second; saved.clear(); }
};

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out) {
    VkLayerDeviceCreateInfo* link = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo*)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr nextGipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr nextGdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    InstanceData inst;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_instances.find(key(pd));
        if (it == g_instances.end()) return VK_ERROR_INITIALIZATION_FAILED;
        inst = it->second;
    }
    auto createDevice = (PFN_vkCreateDevice)nextGipa(inst.instance, "vkCreateDevice");

    VkPhysicalDeviceProperties props;
    inst.GetPhysicalDeviceProperties(pd, &props);
    uint32_t api = inst.appApi < props.apiVersion ? inst.appApi : props.apiVersion;

    // What does the GPU support?
    uint32_t ne = 0;
    inst.EnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> avail(ne);
    inst.EnumerateDeviceExtensionProperties(pd, nullptr, &ne, avail.data());
    auto supported = [&](const char* e) { for (auto& a : avail) if (!strcmp(a.extensionName, e)) return true; return false; };

    VkPhysicalDeviceShaderFloat8FeaturesEXT sF8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR sCm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDevice16BitStorageFeatures s16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features sF16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDevice8BitStorageFeatures s8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
    VkPhysicalDeviceVulkanMemoryModelFeatures sMm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures sSe = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlFeatures sSs = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceShaderIntegerDotProductFeatures sDp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES};
    VkPhysicalDeviceMaintenance4Features sM4 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES};
    {
        // Query support (only structs valid for this device/extension set)
        VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        void** tail = &q.pNext;
        auto add = [&](void* s) { *tail = s; tail = (void**)&((VkBaseOutStructure*)s)->pNext; };
        if (supported(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) add(&sF8);
        if (supported(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) add(&sCm);
        if (props.apiVersion >= VK_API_VERSION_1_1 || supported(VK_KHR_16BIT_STORAGE_EXTENSION_NAME)) add(&s16);
        if (props.apiVersion >= VK_API_VERSION_1_2 || supported(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) add(&sF16);
        if (props.apiVersion >= VK_API_VERSION_1_2 || supported(VK_KHR_8BIT_STORAGE_EXTENSION_NAME)) add(&s8);
        if (props.apiVersion >= VK_API_VERSION_1_2 || supported(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME)) add(&sMm);
        if (props.apiVersion >= VK_API_VERSION_1_2 || supported(VK_KHR_SHADER_SUBGROUP_EXTENDED_TYPES_EXTENSION_NAME)) add(&sSe);
        if (props.apiVersion >= VK_API_VERSION_1_3 || supported(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) add(&sSs);
        if (props.apiVersion >= VK_API_VERSION_1_3 || supported(VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME)) add(&sDp);
        if (props.apiVersion >= VK_API_VERSION_1_3 || supported(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) add(&sM4);
        inst.GetPhysicalDeviceFeatures2(pd, &q);
        // detach our query structs from each other before reusing them below
        for (VkBaseOutStructure* s = (VkBaseOutStructure*)q.pNext; s;) { VkBaseOutStructure* n = s->pNext; s->pNext = nullptr; s = n; }
    }
    VkPhysicalDeviceFeatures core10;
    {
        VkPhysicalDeviceFeatures2 q = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        inst.GetPhysicalDeviceFeatures2(pd, &q);
        core10 = q.features;
    }

    // --- extensions: the game's list + what we need --------------------------
    std::vector<const char*> exts(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    std::vector<std::string> added;
    auto has = [&](const char* e) { for (auto x : exts) if (!strcmp(x, e)) return true; return false; };
    auto need = [&](const char* e) -> bool {
        if (has(e)) return true;
        if (!supported(e)) return false;
        exts.push_back(e); added.push_back(e); return true;
    };
    bool haveF8 = sF8.shaderFloat8 && need(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    bool haveCm = sCm.cooperativeMatrix && need(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    bool ok11 = api >= VK_API_VERSION_1_1 || need(VK_KHR_16BIT_STORAGE_EXTENSION_NAME);
    bool okF16 = api >= VK_API_VERSION_1_2 || need(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
    bool ok8 = api >= VK_API_VERSION_1_2 || need(VK_KHR_8BIT_STORAGE_EXTENSION_NAME);
    bool okMm = api >= VK_API_VERSION_1_2 || need(VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME);
    bool okSe = api >= VK_API_VERSION_1_2 || need(VK_KHR_SHADER_SUBGROUP_EXTENDED_TYPES_EXTENSION_NAME);
    bool okSs = api >= VK_API_VERSION_1_3 || need(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    bool okDp = api >= VK_API_VERSION_1_3 || need(VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME);
    bool okM4 = api >= VK_API_VERSION_1_3 || need(VK_KHR_MAINTENANCE_4_EXTENSION_NAME);

    // --- features: walk the game's chain --------------------------------------
    std::string gameChain;
    VkPhysicalDeviceFeatures2* gF2 = nullptr;
    VkPhysicalDeviceVulkan11Features* g11 = nullptr;
    VkPhysicalDeviceVulkan12Features* g12 = nullptr;
    VkPhysicalDeviceVulkan13Features* g13 = nullptr;
    std::unordered_map<int, VkBaseOutStructure*> found;
    VkBaseOutStructure* last = nullptr;
    for (VkBaseOutStructure* s = (VkBaseOutStructure*)ci->pNext; s; s = s->pNext) {
        last = s;
        found[(int)s->sType] = s;
        if (s->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && s->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
            char b[24]; snprintf(b, sizeof b, " %d", (int)s->sType); gameChain += b;
        }
        switch (s->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: gF2 = (VkPhysicalDeviceFeatures2*)s; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: g11 = (VkPhysicalDeviceVulkan11Features*)s; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: g12 = (VkPhysicalDeviceVulkan12Features*)s; break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: g13 = (VkPhysicalDeviceVulkan13Features*)s; break;
            default: break;
        }
    }
    logf("game vkCreateDevice: API %u.%u, %u extension(s), pNext sTypes:%s, pEnabledFeatures=%s",
         VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), ci->enabledExtensionCount,
         gameChain.empty() ? " (none)" : gameChain.c_str(), ci->pEnabledFeatures ? "yes" : "no");

    Patcher P;
    std::vector<void*> appended;      // our structs to append (all static-lifetime for this call)
    auto take = [&](VkStructureType t) { auto it = found.find((int)t); return it == found.end() ? nullptr : it->second; };

    // FSR-specific extension features
    VkPhysicalDeviceShaderFloat8FeaturesEXT aF8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR aCm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    if (haveF8) {
        auto* g = (VkPhysicalDeviceShaderFloat8FeaturesEXT*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT);
        auto* t = g ? g : &aF8; if (!g) appended.push_back(&aF8);
        P.set(&t->shaderFloat8, sF8.shaderFloat8, "shaderFloat8");
        P.set(&t->shaderFloat8CooperativeMatrix, sF8.shaderFloat8CooperativeMatrix && haveCm, "shaderFloat8CooperativeMatrix");
    }
    if (haveCm) {
        auto* g = (VkPhysicalDeviceCooperativeMatrixFeaturesKHR*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR);
        auto* t = g ? g : &aCm; if (!g) appended.push_back(&aCm);
        P.set(&t->cooperativeMatrix, sCm.cooperativeMatrix, "cooperativeMatrix");
    }

    // 1.1-level
    VkPhysicalDevice16BitStorageFeatures a16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    if (g11) {
        P.set(&g11->storageBuffer16BitAccess, s16.storageBuffer16BitAccess, "storageBuffer16BitAccess");
        P.set(&g11->uniformAndStorageBuffer16BitAccess, s16.uniformAndStorageBuffer16BitAccess, "uniformAndStorageBuffer16BitAccess");
    } else if (ok11) {
        auto* g = (VkPhysicalDevice16BitStorageFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES);
        auto* t = g ? g : &a16;
        size_t before = P.notes.size();
        P.set(&t->storageBuffer16BitAccess, s16.storageBuffer16BitAccess, "storageBuffer16BitAccess");
        P.set(&t->uniformAndStorageBuffer16BitAccess, s16.uniformAndStorageBuffer16BitAccess, "uniformAndStorageBuffer16BitAccess");
        if (!g && P.notes.size() > before) appended.push_back(&a16);
    }

    // 1.2-level
    VkPhysicalDeviceShaderFloat16Int8Features aF16 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDevice8BitStorageFeatures a8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
    VkPhysicalDeviceVulkanMemoryModelFeatures aMm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures aSe = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES};
    if (g12) {
        P.set(&g12->shaderFloat16, sF16.shaderFloat16, "shaderFloat16");
        P.set(&g12->shaderInt8, sF16.shaderInt8, "shaderInt8");
        P.set(&g12->storageBuffer8BitAccess, s8.storageBuffer8BitAccess, "storageBuffer8BitAccess");
        P.set(&g12->uniformAndStorageBuffer8BitAccess, s8.uniformAndStorageBuffer8BitAccess, "uniformAndStorageBuffer8BitAccess");
        P.set(&g12->vulkanMemoryModel, sMm.vulkanMemoryModel, "vulkanMemoryModel");
        P.set(&g12->vulkanMemoryModelDeviceScope, sMm.vulkanMemoryModelDeviceScope, "vulkanMemoryModelDeviceScope");
        P.set(&g12->shaderSubgroupExtendedTypes, sSe.shaderSubgroupExtendedTypes, "shaderSubgroupExtendedTypes");
    } else {
        if (okF16) {
            auto* g = (VkPhysicalDeviceShaderFloat16Int8Features*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES);
            auto* t = g ? g : &aF16; size_t b = P.notes.size();
            P.set(&t->shaderFloat16, sF16.shaderFloat16, "shaderFloat16");
            P.set(&t->shaderInt8, sF16.shaderInt8, "shaderInt8");
            if (!g && P.notes.size() > b) appended.push_back(&aF16);
        }
        if (ok8) {
            auto* g = (VkPhysicalDevice8BitStorageFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES);
            auto* t = g ? g : &a8; size_t b = P.notes.size();
            P.set(&t->storageBuffer8BitAccess, s8.storageBuffer8BitAccess, "storageBuffer8BitAccess");
            P.set(&t->uniformAndStorageBuffer8BitAccess, s8.uniformAndStorageBuffer8BitAccess, "uniformAndStorageBuffer8BitAccess");
            if (!g && P.notes.size() > b) appended.push_back(&a8);
        }
        if (okMm) {
            auto* g = (VkPhysicalDeviceVulkanMemoryModelFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES);
            auto* t = g ? g : &aMm; size_t b = P.notes.size();
            P.set(&t->vulkanMemoryModel, sMm.vulkanMemoryModel, "vulkanMemoryModel");
            P.set(&t->vulkanMemoryModelDeviceScope, sMm.vulkanMemoryModelDeviceScope, "vulkanMemoryModelDeviceScope");
            if (!g && P.notes.size() > b) appended.push_back(&aMm);
        }
        if (okSe) {
            auto* g = (VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES);
            auto* t = g ? g : &aSe; size_t b = P.notes.size();
            P.set(&t->shaderSubgroupExtendedTypes, sSe.shaderSubgroupExtendedTypes, "shaderSubgroupExtendedTypes");
            if (!g && P.notes.size() > b) appended.push_back(&aSe);
        }
    }

    // 1.3-level
    VkPhysicalDeviceSubgroupSizeControlFeatures aSs = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceShaderIntegerDotProductFeatures aDp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES};
    VkPhysicalDeviceMaintenance4Features aM4 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES};
    if (g13) {
        P.set(&g13->subgroupSizeControl, sSs.subgroupSizeControl, "subgroupSizeControl");
        P.set(&g13->computeFullSubgroups, sSs.computeFullSubgroups, "computeFullSubgroups");
        P.set(&g13->shaderIntegerDotProduct, sDp.shaderIntegerDotProduct, "shaderIntegerDotProduct");
        P.set(&g13->maintenance4, sM4.maintenance4, "maintenance4");
    } else {
        if (okSs) {
            auto* g = (VkPhysicalDeviceSubgroupSizeControlFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES);
            auto* t = g ? g : &aSs; size_t b = P.notes.size();
            P.set(&t->subgroupSizeControl, sSs.subgroupSizeControl, "subgroupSizeControl");
            P.set(&t->computeFullSubgroups, sSs.computeFullSubgroups, "computeFullSubgroups");
            if (!g && P.notes.size() > b) appended.push_back(&aSs);
        }
        if (okDp) {
            auto* g = (VkPhysicalDeviceShaderIntegerDotProductFeatures*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES);
            auto* t = g ? g : &aDp; size_t b = P.notes.size();
            P.set(&t->shaderIntegerDotProduct, sDp.shaderIntegerDotProduct, "shaderIntegerDotProduct");
            if (!g && P.notes.size() > b) appended.push_back(&aDp);
        }
        if (okM4) {
            auto* g = (VkPhysicalDeviceMaintenance4Features*)take(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES);
            auto* t = g ? g : &aM4; size_t b = P.notes.size();
            P.set(&t->maintenance4, sM4.maintenance4, "maintenance4");
            if (!g && P.notes.size() > b) appended.push_back(&aM4);
        }
    }

    // core 1.0: shaderInt16 (pEnabledFeatures or VkPhysicalDeviceFeatures2)
    VkDeviceCreateInfo ci2 = *ci;
    VkPhysicalDeviceFeatures f10 = {};
    if (gF2) P.set(&gF2->features.shaderInt16, core10.shaderInt16, "shaderInt16");
    else {
        if (ci->pEnabledFeatures) f10 = *ci->pEnabledFeatures;
        if (core10.shaderInt16 && !f10.shaderInt16) { f10.shaderInt16 = VK_TRUE; P.notes.push_back("shaderInt16"); }
        ci2.pEnabledFeatures = &f10;
    }

    // Append our structs at the end of the game's chain (restored afterwards)
    void* savedTailNext = nullptr;
    VkBaseOutStructure* chainTail = last;
    for (size_t i = 0; i + 1 < appended.size(); ++i) ((VkBaseOutStructure*)appended[i])->pNext = (VkBaseOutStructure*)appended[i + 1];
    if (!appended.empty()) {
        ((VkBaseOutStructure*)appended.back())->pNext = nullptr;
        if (chainTail) { savedTailNext = chainTail->pNext; chainTail->pNext = (VkBaseOutStructure*)appended[0]; }
        else ci2.pNext = appended[0];
    }
    ci2.enabledExtensionCount = (uint32_t)exts.size();
    ci2.ppEnabledExtensionNames = exts.data();

    std::string a, f;
    for (auto& s : added) a += " " + s;
    for (auto& s : P.notes) f += " " + s;
    logf("adding extensions:%s", a.empty() ? " (none)" : a.c_str());
    logf("enabling features:%s", f.empty() ? " (none)" : f.c_str());

    VkResult r = createDevice(pd, &ci2, alloc, out);

    if (chainTail && !appended.empty()) chainTail->pNext = (VkBaseOutStructure*)savedTailNext;
    P.restore();

    if (r != VK_SUCCESS) { logf("vkCreateDevice with additions FAILED (%d)", (int)r); return r; }
    DeviceData dd;
    dd.nextGdpa = nextGdpa;
    dd.DestroyDevice = (PFN_vkDestroyDevice)nextGdpa(*out, "vkDestroyDevice");
    std::lock_guard<std::mutex> lk(g_mtx);
    g_devices[key(*out)] = dd;
    logf("device created OK (%s)", props.deviceName);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice dev, const VkAllocationCallbacks* alloc) {
    PFN_vkDestroyDevice fn;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_devices.find(key(dev));
        if (it == g_devices.end()) return;
        fn = it->second.DestroyDevice;
        g_devices.erase(it);
    }
    fn(dev, alloc);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance inst, const char* name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)&GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&GetDeviceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)&CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)&DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)&CreateDevice;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)&DestroyDevice;
    if (!inst) return nullptr;
    PFN_vkGetInstanceProcAddr next;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_instances.find(key(inst));
        if (it == g_instances.end()) return nullptr;
        next = it->second.nextGipa;
    }
    return next(inst, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dev, const char* name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)&DestroyDevice;
    PFN_vkGetDeviceProcAddr next;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_devices.find(key(dev));
        if (it == g_devices.end()) return nullptr;
        next = it->second.nextGdpa;
    }
    return next(dev, name);
}

}  // namespace

LAYER_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = &GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = &GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}
