#!/bin/bash
# Starts a TEST Xwayland/sommelier, separate from the session (first free display number),
# with glamor on Zink -> libmali + VK_LAYER_MALI_dmabuf_export => DRI3 available.
# Usage: dmabuf-export/test-xwayland-zink.sh [seconds]     (default 900, then exits)
# Then: DISPLAY=:N mali-vk vkcube --wsi xcb   (N = newest /tmp/.X11-unix/X*)
# Layer used: dmabuf-export/build/ if present, else the git-tracked .so.
HERE=$(cd "$(dirname "$0")" && pwd)
L=$HERE/build; [ -f "$L/libVkLayer_MALI_dmabuf_export.so" ] || L=$HERE
T=$(mktemp -d /tmp/dmabuf-export-layer.XXXXXX)
cp "$L/libVkLayer_MALI_dmabuf_export.so" "$HERE/VkLayer_MALI_dmabuf_export.json" "$T/"
ICD=/usr/local/lib/mali-native/mali_icd.json
unset GALLIUM_DRIVER VTEST_SOCKET_NAME LIBGL_ALWAYS_SOFTWARE VN_DEBUG
export MESA_LOADER_DRIVER_OVERRIDE=zink ZINK_DEBUG=quiet MALI_DMABUF_EXPORT=1
export MALI_DMABUF_EXPORT_DEBUG="${MALI_DMABUF_EXPORT_DEBUG:-0}"
export VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers:$T
DRM_NODE="${MALI_DRM_RENDER_NODE:-$(ls /dev/dri/renderD* 2>/dev/null | head -n 1)}"
exec sommelier -X --glamor --force-drm-device="${DRM_NODE:-/dev/dri/renderD128}" --display=/run/chrome/wayland-0 \
    --noop-driver --enable-linux-dmabuf --xwayland-path=/usr/bin/Xwayland -- sleep "${1:-900}"
