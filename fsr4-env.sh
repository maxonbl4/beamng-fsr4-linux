#!/bin/sh
# Adds the FSR 4 pieces (fake NGX core + Vulkan feature layer) to the game's
# environment, then runs the game. run-beamng.sh puts this right in front of
# the game binary, so under Steam it runs inside Steam Linux Runtime's
# container and extends the container's own library path instead of the host's.
#   FSR4NGX_LAYER=0     skip the Vulkan layer
#   FSR4NGX_MODE=...    passthrough (bilinear only) / log (no GPU work)
D="$(cd "$(dirname "$0")" && pwd)"
B="$D/build"
if [ -f "$B/libnvidia-ngx.so.1" ]; then
    mkdir -p "$D/logs"
    export LD_LIBRARY_PATH="$B${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export FSR4NGX_LOG="$D/logs/ngx.log"
    export FSR4LAYER_LOG="$D/logs/ngx.log"
    export FSR4NGX_DLL="${FSR4NGX_DLL:-$(cat "$B/fsr4_dll_path.txt" 2>/dev/null)}"
    export FSR4NGX_CONF="$D/fsr4ngx.conf"
    [ -f "$FSR4NGX_CONF" ] || printf '# FSR 4 live settings (applied within a second, no restart)\n# RCAS sharpening, 0 = off .. 1 = max\nsharpness = 0.3\n' > "$FSR4NGX_CONF"
    if [ "${FSR4NGX_LAYER:-1}" != "0" ]; then
        export VK_ADD_LAYER_PATH="$B${VK_ADD_LAYER_PATH:+:$VK_ADD_LAYER_PATH}"
        export VK_INSTANCE_LAYERS="VK_LAYER_FSR4NGX_features${VK_INSTANCE_LAYERS:+:$VK_INSTANCE_LAYERS}"
    fi
    echo "=== run $(date '+%F %T') (layer: ${FSR4NGX_LAYER:-1}, mode: ${FSR4NGX_MODE:-fsr4}, container: $([ -e /run/host ] && echo yes || echo no)) ===" >> "$FSR4NGX_LOG"
fi
exec "$@"
