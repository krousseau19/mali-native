#!/bin/bash
# Quick DX12 check without starting a game: runs d3d12test.exe through Proton + mali-vkd3d
# inside an existing Proton prefix (any installed Windows game).
#   steam/d3d12test/run.sh <AppID>         (Steam must be running, started by test_steam_mali.sh)
# Result: <prefix>/drive_c/d3d12test.txt ; logs wine.log / vkd3d.log next to this script.
# Rebuild d3d12test.exe (clang/lld, ARM64 Windows target):
#   clang --target=aarch64-pc-windows-msvc -O1 -ffreestanding -fno-stack-protector -c t.c -o t.obj \
#   && llvm-dlltool -m arm64 -d k32.def -l k32.lib \
#   && lld-link /subsystem:console /entry:mainCRTStartup /nodefaultlib t.obj k32.lib /out:d3d12test.exe
set -e
T=$(cd "$(dirname "$0")" && pwd)
APP="${1:?usage: $0 <AppID of an installed Proton game>}"
S=$HOME/.local/share/Steam
PFX=$S/steamapps/compatdata/$APP
[ -d "$PFX/pfx" ] || { echo "no Proton prefix $PFX (start the game once)"; exit 1; }
# Reuse the environment of the running Steam client (sommelier display, Mali ICD, bwrap...).
SP=$(pgrep -xo steam) || { echo "Steam is not running (start ~/test_steam_mali.sh)"; exit 1; }
while IFS= read -r -d '' l; do [[ "$l" == *=* ]] && export "$l"; done < "/proc/$SP/environ"
export STEAM_COMPAT_CLIENT_INSTALL_PATH=$S STEAM_COMPAT_DATA_PATH=$PFX SteamAppId=$APP SteamGameId=$APP STEAM_COMPAT_APP_ID=$APP
export MALI_VKD3D_LOG=$T/wine.log VKD3D_LOG_FILE=$T/vkd3d.log
/usr/local/bin/mali-vkd3d "$S/steamapps/common/SteamLinuxRuntime_4-arm64/_v2-entry-point" --verb=waitforexitandrun -- \
    "$S/steamapps/common/Proton Experimental (ARM64)/proton" waitforexitandrun "$T/d3d12test.exe"
cat "$PFX/pfx/drive_c/d3d12test.txt"
