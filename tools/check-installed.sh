#!/bin/sh
# Compares the repository (current branch) with the files installed on the system.
# Exit code 0 = everything matches.
cd "$(dirname "$0")/.." || exit 1
I=/usr/local/lib/mali-native
st=0
chk() { if cmp -s "$1" "$2"; then echo "OK    $1"; else echo "DIFF  $1  <->  $2"; st=1; fi; }
bad() { echo "DIFF  $1"; st=1; }

# vk: libmali is generated from /opt/libmali by vk/install-mali-native.sh (not stored here).
SRC=$(ls /opt/libmali/libmali.so.* 2>/dev/null | head -n 1)
LIB=$I/$(basename "${SRC:-libmali.so.missing}")
if [ -z "$SRC" ]; then bad "vk: /opt/libmali/libmali.so.* not found"
elif [ ! -f "$LIB" ]; then bad "vk: $LIB not installed (new ChromeOS libmali? run tools/install.sh vk)"
elif ! readelf -V "$LIB" 2>/dev/null | grep -q GLIBC_ABI_DT_RELR || \
     ! readelf -d "$LIB" 2>/dev/null | grep -q 'RUNPATH.*\$ORIGIN:/usr/local/lib/mali-native'; then
     bad "vk: $LIB is not patched (run tools/install.sh vk)"
elif ! grep -q "\"$LIB\"" $I/mali_icd.json 2>/dev/null; then bad "vk: $I/mali_icd.json does not point to $LIB"
else echo "OK    vk: $LIB (patched copy of $SRC)"; fi
chk vk/mali-vk                                  /usr/local/bin/mali-vk

chk compat-layer/libVkLayer_mali_compat.so      $I/layers/libVkLayer_mali_compat.so
chk compat-layer/VkLayer_mali_compat.json       $I/layers/VkLayer_mali_compat.json
chk wsi/libVkLayer_window_system_integration.so $I/layers/libVkLayer_window_system_integration.so
chk wsi/VkLayer_window_system_integration.json  $I/layers/VkLayer_window_system_integration.json
chk dmabuf-export/libVkLayer_MALI_dmabuf_export.so $I/layers/libVkLayer_MALI_dmabuf_export.so
chk dmabuf-export/VkLayer_MALI_dmabuf_export.json  $I/layers/VkLayer_MALI_dmabuf_export.json
chk gl/mali-gl                                  /usr/local/bin/mali-gl
chk steam/mali-proton                           /usr/local/bin/mali-proton
chk steam/mali-vkd3d                            /usr/local/bin/mali-vkd3d
chk steam/mali-dxvk                             /usr/local/bin/mali-dxvk
chk steam/mali-wrapper-common.sh                $I/mali-wrapper-common.sh
chk steam/mali-game-guard.sh                    $I/mali-game-guard.sh
chk steam/mali-mem-profile.sh                   $I/mali-mem-profile.sh
chk steam/mali-pad-access.sh                    $I/mali-pad-access.sh
chk steam/test_steam_mali.sh                    "$HOME/test_steam_mali.sh"
# optional: only checked once installed (tools/install.sh blender)
[ -e /usr/local/bin/mali-blender ] && chk blender/mali-blender /usr/local/bin/mali-blender

# sommelier-gaming: regenerated from the installed sommelier and compared.
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
if python3 -I steam/make-sommelier-gaming.py /usr/local/bin/sommelier "$T/sg" >/dev/null 2>&1; then
    chk "$T/sg" /usr/local/bin/sommelier-gaming | sed "s|$T/sg|steam/sommelier-gaming (generated)|"
    cmp -s "$T/sg" /usr/local/bin/sommelier-gaming || st=1
else
    bad "steam: cannot generate sommelier-gaming from /usr/local/bin/sommelier"
fi
exit $st
