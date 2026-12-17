// Smoke test: load the fake core the same way the game's NGX lib does
// (dlopen by soname + dlsym) and walk the capability / optimal-settings path.
#include <cstdio>
#include <dlfcn.h>

struct ID3D11Resource; struct ID3D12Resource;
typedef unsigned int R;
// Same interface order as NVIDIA's NVSDK_NGX_Parameter
struct P {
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

int main() {
    void* h = dlopen("libnvidia-ngx.so.1", RTLD_NOW);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 1; }
    const char* names[] = {"NVSDK_NGX_VULKAN_Init", "NVSDK_NGX_VULKAN_Shutdown",
        "NVSDK_NGX_VULKAN_GetParameters", "NVSDK_NGX_VULKAN_GetScratchBufferSize",
        "NVSDK_NGX_VULKAN_CreateFeature", "NVSDK_NGX_VULKAN_EvaluateFeature",
        "NVSDK_NGX_VULKAN_ReleaseFeature"};
    for (const char* n : names)   // the 7 the game's lib treats as mandatory
        if (!dlsym(h, n)) { printf("MISSING %s\n", n); return 1; }

    auto caps = (R(*)(P**))dlsym(h, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    P* p = nullptr;
    if (caps(&p) != 1 || !p) { printf("caps failed\n"); return 1; }
    int avail = 0; p->Get("SuperSampling.Available", &avail);
    void* cb = nullptr; p->Get("DLSSOptimalSettingsCallback", &cb);
    printf("Available=%d callback=%p\n", avail, cb);

    p->Set("Width", 2560u); p->Set("Height", 1440u); p->Set("PerfQualityValue", 2);
    R r = ((R(*)(P*))cb)(p);
    unsigned ow = 0, oh = 0; p->Get("OutWidth", &ow); p->Get("OutHeight", &oh);
    printf("optimal r=0x%x -> %ux%u\n", r, ow, oh);
    return (avail == 1 && ow == 1707 && oh == 960) ? 0 : 2;
}
