// Microsoft-ABI wrappers around the real (Linux) Vulkan entry points.
// The DLL only ever sees w_* functions: from its vulkan-1.dll imports, from
// vkGetDeviceProcAddr / vkGetInstanceProcAddr, and from GetProcAddress.
#include "pe.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

struct VkWrapEntry { const char* name; void* wrapper; void** real; };

// FSR4PE_VKTRACE=1 logs every Vulkan call the DLL makes (first few thousand);
// failures (negative VkResult) are always logged.
int g_traceBudget = -1;
inline void VK_TRACE(const char* n) {
    if (g_traceBudget < 0) { const char* e = getenv("FSR4PE_VKTRACE"); g_traceBudget = (e && *e == '1') ? 4000 : 0; }
    if (g_traceBudget > 0) { --g_traceBudget; pe::logf("vk> %s", n); }
}
inline void vkTraceFail(const char* n, VkResult r) { pe::logf("vk> %s FAILED: VkResult %d", n, (int)r); }

#include "vkwrap_gen.inc"

std::once_flag g_once;
std::unordered_map<std::string, const VkWrapEntry*> g_map;
void* g_libvulkan = nullptr;
PFN_vkGetInstanceProcAddr g_gipa = nullptr;

void init() {
    std::call_once(g_once, [] {
        for (const VkWrapEntry& e : kVkWraps) g_map[e.name] = &e;
        g_libvulkan = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
        if (!g_libvulkan) g_libvulkan = dlopen("libvulkan.so.1", RTLD_NOW);
        if (g_libvulkan) g_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_libvulkan, "vkGetInstanceProcAddr");
        pe::logf("vkwrap: %zu wrappers, libvulkan %s", g_map.size(), g_libvulkan ? "ok" : "MISSING");
    });
}

const VkWrapEntry* find(const char* name) {
    init();
    auto it = g_map.find(name);
    return it == g_map.end() ? nullptr : it->second;
}

// Real device-level resolver (whatever the host gave us, else the loader's)
PFN_vkGetDeviceProcAddr realGdpa(VkDevice) {
    static PFN_vkGetDeviceProcAddr p = nullptr;
    if (!p && g_libvulkan) p = (PFN_vkGetDeviceProcAddr)dlsym(g_libvulkan, "vkGetDeviceProcAddr");
    return p;
}

MSABI PFN_vkVoidFunction w_GetDeviceProcAddr(VkDevice dev, const char* name) {
    if (!name) return nullptr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&w_GetDeviceProcAddr;
    const VkWrapEntry* e = find(name);
    PFN_vkGetDeviceProcAddr gdpa = realGdpa(dev);
    PFN_vkVoidFunction real = gdpa ? gdpa(dev, name) : nullptr;
    if (!real) return nullptr;                       // not available on this device: say so
    if (!e) { pe::logf("vkwrap: no wrapper for device fn %s -> NULL", name); return nullptr; }
    *e->real = (void*)real;
    return (PFN_vkVoidFunction)e->wrapper;
}

MSABI PFN_vkVoidFunction w_GetInstanceProcAddr(VkInstance inst, const char* name) {
    if (!name) return nullptr;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)&w_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)&w_GetDeviceProcAddr;
    init();
    const VkWrapEntry* e = find(name);
    PFN_vkVoidFunction real = g_gipa ? g_gipa(inst, name) : nullptr;
    if (!real) return nullptr;
    if (!e) { pe::logf("vkwrap: no wrapper for instance fn %s -> NULL", name); return nullptr; }
    *e->real = (void*)real;
    return (PFN_vkVoidFunction)e->wrapper;
}

}  // namespace

namespace pe {

// Static imports (vulkan-1.dll!vkFoo) and GetProcAddress(vulkan-1, ...):
// bind to the loader's exported trampoline, which dispatches on the handle.
void* vkWrapperFor(const char* name) {
    const VkWrapEntry* e = find(name);
    if (!e) return nullptr;
    if (!*e->real && g_libvulkan) *e->real = dlsym(g_libvulkan, name);
    if (!*e->real && g_gipa) *e->real = (void*)g_gipa(VK_NULL_HANDLE, name);
    if (!*e->real) { pe::logf("vkwrap: %s not exported by libvulkan", name); return nullptr; }
    return e->wrapper;
}

void* vkGetDeviceProcAddrWrapper() { init(); return (void*)&w_GetDeviceProcAddr; }
void* vkGetInstanceProcAddrWrapper() { init(); return (void*)&w_GetInstanceProcAddr; }

}  // namespace pe
