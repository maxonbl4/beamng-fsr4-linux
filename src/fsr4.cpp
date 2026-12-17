// FSR 4 backend: maps DLSS-style inputs onto the FidelityFX upscale API and
// calls AMD's signed Vulkan DLL through the PE loader.
//
// Env:
//   FSR4NGX_DLL           path to amd_fidelityfx_upscaler_vk.dll (required)
//   FSR4NGX_SHARPNESS     0..1, enables FSR's RCAS pass when > 0 (default 0)
//   FSR4NGX_CONF          optional live config file, re-read when it changes:
//                           sharpness = 0.3      (overrides FSR4NGX_SHARPNESS)
//   FSR4NGX_JITTER_SIGN   +1 (default) or -1 if a game reports jitter inverted
//   FSR4NGX_NEAR / _FAR / _FOV   camera hints (defaults 0.1 / 10000 / 1.0 rad)
//   FSR4NGX_DEBUG_VIEW=1  FSR's debug visualization
#include "fsr4.h"
#include "pe/pe.h"

#include "ffx_api.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <mutex>
#include <string>

namespace {

void (*g_log)(const char*) = nullptr;
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    char b[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (g_log) g_log(b); else fprintf(stderr, "[fsr4] %s\n", b);
}

typedef ffxReturnCode_t (MSABI *PfnCreate)(ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnDestroy)(ffxContext*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (MSABI *PfnQuery)(ffxContext*, ffxQueryDescHeader*);
typedef ffxReturnCode_t (MSABI *PfnDispatch)(ffxContext*, const ffxDispatchDescHeader*);
typedef ffxReturnCode_t (MSABI *PfnConfigure)(ffxContext*, const ffxConfigureDescHeader*);

std::mutex g_mtx;
bool g_tried = false, g_ok = false;
PfnCreate g_create; PfnDestroy g_destroy; PfnQuery g_query; PfnDispatch g_dispatch; PfnConfigure g_configure;

MSABI void dllMessage(uint32_t type, const uint16_t* msg) {
    std::string s;
    for (; msg && *msg; ++msg) s += *msg < 0x80 ? (char)*msg : '?';
    logf("FSR %s: %s", type == 0 ? "error" : "warning", s.c_str());
}

float envf(const char* n, float d) { const char* v = getenv(n); return v ? (float)atof(v) : d; }

// Live settings: FSR4NGX_CONF is checked about twice a second (every 30th
// dispatch) and re-parsed when its mtime changes, so values can be tuned
// while the game runs. Render thread only.
struct Live { float sharpness; };
Live& live() {
    static Live l = {envf("FSR4NGX_SHARPNESS", 0.0f)};
    static const char* path = getenv("FSR4NGX_CONF");
    static uint32_t tick = 0;
    static struct timespec seen = {0, 0};
    if (!path || (tick++ % 30) != 0) return l;
    struct stat st;
    if (stat(path, &st) != 0 || (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec)) return l;
    seen = st.st_mtim;
    FILE* f = fopen(path, "r");
    if (!f) return l;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char key[64]; float v;
        if (line[0] == '#' || sscanf(line, " %63[a-z_] = %f", key, &v) != 2) continue;
        if (!strcmp(key, "sharpness")) l.sharpness = v < 0 ? 0 : v > 1 ? 1 : v;
    }
    fclose(f);
    logf("config %s: sharpness %.2f", path, l.sharpness);
    return l;
}

struct Ctx {
    ffxContext ffx = nullptr;
    std::string provider;
    Fsr4CreateInfo ci;
    uint64_t frames = 0;
};

FfxApiResource resource(const Fsr4Image& im, uint32_t state) {
    if (!im.image) return FfxApiResource{};
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = im.format;
    ci.extent = {im.width, im.height, 1};
    ci.mipLevels = im.mips ? im.mips : 1;
    ci.arrayLayers = 1;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (im.readWrite ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    return ffxApiGetResourceVK((void*)im.image, ffxApiGetImageResourceDescriptionVK(im.image, ci, 0), state);
}

}  // namespace

namespace fsr4 {

void setLogger(void (*fn)(const char*)) { g_log = fn; pe::setLogger(fn); }

bool load() {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_tried) return g_ok;
    g_tried = true;
    const char* path = getenv("FSR4NGX_DLL");
    if (!path || !*path) { logf("FSR4NGX_DLL not set - FSR 4 disabled"); return false; }
    std::string err;
    pe::Module* m = pe::load(path, err);
    if (!m) { logf("loading %s failed: %s", path, err.c_str()); return false; }
    g_create = (PfnCreate)pe::getExport(m, "ffxCreateContext");
    g_destroy = (PfnDestroy)pe::getExport(m, "ffxDestroyContext");
    g_query = (PfnQuery)pe::getExport(m, "ffxQuery");
    g_dispatch = (PfnDispatch)pe::getExport(m, "ffxDispatch");
    g_configure = (PfnConfigure)pe::getExport(m, "ffxConfigure");
    if (!g_create || !g_destroy || !g_query || !g_dispatch || !g_configure) { logf("DLL lacks FFX exports"); return false; }
    ffxConfigureDescGlobalDebug dbg = {};
    dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    dbg.fpMessage = (ffxApiMessage)&dllMessage;
    dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    PE_GUARDED(g_configure(nullptr, &dbg.header), {});
    g_ok = !pe::poisoned();
    logf("FSR DLL loaded: %s", path);
    return g_ok;
}

void* create(VkPhysicalDevice pd, VkDevice dev, const Fsr4CreateInfo& ci) {
    if (!load() || pe::poisoned()) return nullptr;
    ffxCreateBackendVKDesc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    be.deviceContext = {dev, pd, (PFN_vkGetDeviceProcAddr)pe::vkGetDeviceProcAddrWrapper()};
    ffxCreateContextDescUpscaleVersion ver = {};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.header.pNext = &be.header;
    ver.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale up = {};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &ver.header;
    // NVSDK_NGX_DLSS_Feature_Flags: IsHDR 1, MVLowRes 2, MVJittered 4, DepthInverted 8, AutoExposure 64
    uint32_t f = 0;
    if (ci.dlssFlags & 1) f |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (!(ci.dlssFlags & 2)) f |= FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
    if (ci.dlssFlags & 4) f |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (ci.dlssFlags & 8) f |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (ci.dlssFlags & 64) f |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (getenv("FSR4NGX_DEBUG_VIEW")) f |= FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION;
    up.flags = f;
    up.maxRenderSize = {ci.renderW, ci.renderH};
    up.maxUpscaleSize = {ci.outW, ci.outH};
    up.fpMessage = (ffxApiMessage)&dllMessage;

    Ctx* c = new Ctx;
    c->ci = ci;
    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = g_create(&c->ffx, &up.header, nullptr), { r = FFX_API_RETURN_ERROR; });
    if (r != FFX_API_RETURN_OK || !c->ffx) {
        logf("ffxCreateContext failed (%u)", r);
        delete c;
        return nullptr;
    }
    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    PE_GUARDED(g_query(&c->ffx, &pv.header), {});
    c->provider = pv.versionName ? pv.versionName : "?";
    logf("FSR context: provider %s, render %ux%u -> %ux%u, ffx flags 0x%x (dlss flags %d)",
         c->provider.c_str(), ci.renderW, ci.renderH, ci.outW, ci.outH, f, ci.dlssFlags);
    return c;
}

bool evaluate(void* ctx, const Fsr4EvalInfo& e) {
    Ctx* c = (Ctx*)ctx;
    if (!c || pe::poisoned()) return false;
    static const float jsign = envf("FSR4NGX_JITTER_SIGN", 1.0f);
    const float sharp = live().sharpness;
    static const float camNear = envf("FSR4NGX_NEAR", 0.1f);
    static const float camFar = envf("FSR4NGX_FAR", 10000.0f);
    static const float camFov = envf("FSR4NGX_FOV", 1.0f);

    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = e.cb;
    d.color = resource(e.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.depth = resource(e.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = resource(e.motionVectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.exposure = resource(e.exposure, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.reactive = resource(e.reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.transparencyAndComposition = resource(e.transparency, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.output = resource(e.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    d.jitterOffset = {jsign * e.jitterX, jsign * e.jitterY};
    d.motionVectorScale = {e.mvScaleX, e.mvScaleY};
    d.renderSize = {e.renderW, e.renderH};
    d.upscaleSize = {e.outW, e.outH};
    d.enableSharpening = sharp > 0.0f;
    d.sharpness = sharp;
    d.frameTimeDelta = e.frameTimeMs > 0 ? e.frameTimeMs : 16.6f;
    d.preExposure = e.preExposure > 0 ? e.preExposure : 1.0f;
    d.reset = e.reset || c->frames == 0;
    d.cameraNear = camNear;
    d.cameraFar = camFar;
    d.cameraFovAngleVertical = camFov;
    d.viewSpaceToMetersFactor = 1.0f;
    d.flags = getenv("FSR4NGX_DEBUG_VIEW") ? FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW : 0;

    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    PE_GUARDED(r = g_dispatch(&c->ffx, &d.header), { r = FFX_API_RETURN_ERROR; });
    if (r != FFX_API_RETURN_OK) {
        static int reported = 0;
        if (reported++ < 5) logf("ffxDispatch failed (%u)", r);
        return false;
    }
    if (c->frames++ == 0)
        logf("FSR first dispatch OK: render %ux%u -> %ux%u, jitter %.3f,%.3f, mvScale %.0f,%.0f, preExposure %g",
             e.renderW, e.renderH, e.outW, e.outH, d.jitterOffset.x, d.jitterOffset.y, e.mvScaleX, e.mvScaleY, d.preExposure);
    return true;
}

void destroy(void* ctx) {
    Ctx* c = (Ctx*)ctx;
    if (!c) return;
    if (c->ffx && !pe::poisoned()) PE_GUARDED(g_destroy(&c->ffx, nullptr), {});
    logf("FSR context destroyed after %llu frames", (unsigned long long)c->frames);
    delete c;
}

const char* provider(void* ctx) { return ctx ? ((Ctx*)ctx)->provider.c_str() : "none"; }

}  // namespace fsr4
