#!/usr/bin/env bash
# Starts native BeamNG.drive with FSR 4 behind the game's DLSS option.
#
#   In Steam launch options (normal way, Steam Linux Runtime included):
#       /path/to/run-beamng.sh %command%
#     The command Steam built is kept as is; fsr4-env.sh is inserted right
#     before the game binary, i.e. inside the runtime's container.
#
#   Directly, for testing (Steam must be running):
#       ./run-beamng.sh [game args]
#
# Logs: logs/ngx.log. Live FSR settings: fsr4ngx.conf. Toggles: see fsr4-env.sh.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
INNER="$DIR/fsr4-env.sh"

# --- launched by Steam with %command% --------------------------------------
if [ $# -gt 0 ] && [[ "$1" == /* || "$1" == *=* || -x "$1" ]] && [[ "$*" == *BeamNG.drive.x64* ]]; then
    args=()
    inserted=0
    for a in "$@"; do
        if [ $inserted = 0 ] && [[ "$a" == */BeamNG.drive.x64 ]]; then
            args+=("$INNER")
            inserted=1
        fi
        args+=("$a")
    done
    exec "${args[@]}"
fi

# --- direct start ------------------------------------------------------------
GAME="${BEAMNG_DIR:-$HOME/.local/share/Steam/steamapps/common/BeamNG.drive}"
# Started outside the desktop session (no Wayland/X vars)? Borrow them from Steam.
if [ -z "${WAYLAND_DISPLAY:-}" ] && [ -z "${DISPLAY:-}" ]; then
    SP="$(pgrep -x steam | head -1 || true)"
    if [ -n "$SP" ]; then
        while IFS= read -r -d '' kv; do
            case "$kv" in
                WAYLAND_DISPLAY=*|DISPLAY=*|XDG_RUNTIME_DIR=*|DBUS_SESSION_BUS_ADDRESS=*|\
                HYPRLAND_INSTANCE_SIGNATURE=*|XDG_SESSION_TYPE=*|XDG_CURRENT_DESKTOP=*|XAUTHORITY=*)
                    export "$kv" ;;
            esac
        done < "/proc/$SP/environ"
    fi
fi
export SteamAppId=284160
export SteamGameId=284160
cd "$GAME"
exec "$INNER" ./BinLinux/BeamNG.drive.x64 "$@"
