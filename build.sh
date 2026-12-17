#!/usr/bin/env bash
# Builds everything into build/:
#   libnvidia-ngx.so.1        fake NGX core (DLSS -> FSR 4)
#   libVkLayer_fsr4ngx.so     Vulkan layer enabling FSR 4's device features
#   fsr4probe / fsr4run / ngxtest   test tools
# Fetches Vulkan-Headers and AMD FSR SDK 2.4.0 (MIT headers + signed DLL).
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
VKH="$DIR/third_party/Vulkan-Headers"
SDK="$DIR/third_party/FidelityFX-SDK"
SDK_COMMIT=7539ae8b6568ad29ed78a753404351daf3b5cca7     # "AMD FSR SDK 2.4.0"
DLL_SHA256=4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7
B="$DIR/build"
mkdir -p "$B" "$DIR/third_party"

if [ ! -f "$VKH/include/vulkan/vulkan_core.h" ]; then
    git clone --depth 1 https://github.com/KhronosGroup/Vulkan-Headers "$VKH"
fi
if [ ! -f "$SDK/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll" ]; then
    rm -rf "$SDK"
    git clone --filter=blob:none --no-checkout https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK "$SDK"
    git -C "$SDK" sparse-checkout set --no-cone \
        /Kits/FidelityFX/api/include/ /Kits/FidelityFX/upscalers/include/ \
        /Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll /Kits/FidelityFX/docs/license.md
    git -C "$SDK" -c advice.detachedHead=false checkout "$SDK_COMMIT"
fi
DLL="$SDK/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll"
echo "$DLL_SHA256  $DLL" | sha256sum -c --quiet -

FFX="$SDK/Kits/FidelityFX"
python3 "$DIR/tools/gen_vkwrap.py" "$VKH/registry/vk.xml" "$B/vkwrap_gen.inc"
glslangValidator -V --target-env vulkan1.1 --vn kPassthroughSpv -o "$B/passthrough_spv.h" "$DIR/src/passthrough.comp" >/dev/null

CXX="g++ -std=c++17 -O2 -g -Wall -Wno-unused-function -fno-strict-aliasing -D__declspec(x)="
INC="-I$VKH/include -I$B -I$DIR/src -I$FFX/api/include -I$FFX/upscalers/include"
PE="$DIR/src/pe/pe.cpp $DIR/src/pe/winapi.cpp $DIR/src/pe/msprintf.cpp $DIR/src/pe/vkwrap.cpp"

# fake NGX core
$CXX -fPIC -shared -fvisibility=hidden -Wno-non-virtual-dtor -Wno-delete-non-virtual-dtor $INC \
    -Wl,-Bsymbolic -Wl,-soname,libnvidia-ngx.so.1 -static-libstdc++ -static-libgcc \
    -o "$B/libnvidia-ngx.so.1.new" "$DIR/src/fsr4ngx.cpp" "$DIR/src/fsr4.cpp" $PE -ldl -lpthread
mv -f "$B/libnvidia-ngx.so.1.new" "$B/libnvidia-ngx.so.1"   # rename: a running game keeps the old copy
# Vulkan layer + manifest (absolute library path)
$CXX -fPIC -shared -fvisibility=hidden -static-libstdc++ -static-libgcc -I"$VKH/include" -o "$B/libVkLayer_fsr4ngx.so.new" "$DIR/layer/fsr4layer.cpp" -lpthread
mv -f "$B/libVkLayer_fsr4ngx.so.new" "$B/libVkLayer_fsr4ngx.so"
sed "s|@LIB@|$B/libVkLayer_fsr4ngx.so|" "$DIR/layer/VkLayer_fsr4ngx.json.in" > "$B/VkLayer_fsr4ngx.json"
# tools
$CXX $INC -o "$B/fsr4probe" "$DIR/test/fsr4probe.cpp" $PE -ldl -lpthread 2>/dev/null
$CXX $INC -o "$B/fsr4run" "$DIR/test/fsr4run.cpp" $PE -ldl -lpthread
$CXX $INC -o "$B/ngxtest" "$DIR/test/ngxtest.cpp" -ldl -lpthread
echo "$DLL" > "$B/fsr4_dll_path.txt"
echo "built: libnvidia-ngx.so.1 ($(nm -D --defined-only "$B/libnvidia-ngx.so.1" | grep -c NVSDK_NGX) NGX exports), libVkLayer_fsr4ngx.so, fsr4probe, fsr4run, ngxtest"
