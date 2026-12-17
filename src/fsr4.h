// FSR 4 backend for the fake NGX core: AMD's Vulkan upscaler DLL driven
// through our PE loader. Plain data in, no NGX types here.
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <cstdint>

struct Fsr4Image {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, mips = 1;
    bool readWrite = false;
};

struct Fsr4CreateInfo {
    uint32_t renderW = 0, renderH = 0, outW = 0, outH = 0;
    int dlssFlags = 0;          // NVSDK_NGX_DLSS_Feature_Flags
};

struct Fsr4EvalInfo {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    Fsr4Image color, depth, motionVectors, exposure, reactive, transparency, output;
    float jitterX = 0, jitterY = 0;
    float mvScaleX = 1, mvScaleY = 1;
    float preExposure = 1, frameTimeMs = 16.6f;
    uint32_t renderW = 0, renderH = 0, outW = 0, outH = 0;
    bool reset = false;
};

namespace fsr4 {
void setLogger(void (*fn)(const char*));
// Loads the DLL once (FSR4NGX_DLL). Safe to call repeatedly.
bool load();
// Creates an upscale context on the game's device. nullptr on failure.
void* create(VkPhysicalDevice pd, VkDevice dev, const Fsr4CreateInfo& ci);
bool evaluate(void* ctx, const Fsr4EvalInfo& e);
void destroy(void* ctx);
const char* provider(void* ctx);
}  // namespace fsr4
