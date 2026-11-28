#!/bin/bash
# Launch native ARM64 Steam in Chard (https://github.com/shadowed1/Chard) with the native
# ChromeOS Mali Vulkan stack. sommelier options taken from Chard's chard_sommelier.sh
# (libmali + vulkan-wsi-layer + VK_LAYER_mali_compat). Vulkan games use the Mali GPU
# directly; the Steam UI itself keeps virgl (virpipe). Venus stays the system default.
# Usage: ~/test_steam_mali.sh            (installed by tools/install.sh steam)
#        MALI_STEAM_DRI3=1 ~/test_steam_mali.sh   (experimental DRI3 zero-copy)

ln -sfn "$HOME/.local/share/Steam/linuxarm64" "$HOME/.steam/sdkarm64"
ln -sfn "$HOME/.local/share/Steam/linux64" "$HOME/.steam/sdk64"
ln -sfn "$HOME/.local/share/Steam/linux32" "$HOME/.steam/sdk32"
ln -sfn "$HOME/.local/share/Steam/ubuntu12_64" "$HOME/.steam/bin64"
ln -sfn "$HOME/.local/share/Steam/ubuntu12_32" "$HOME/.steam/bin32"

# Use sommelier-gaming (keeps --application-id=org.chromium.arc.session.1
# without overwriting it to org.chromium.guest_os.termina.*, required for
# ChromeOS Exo native mouse capture / pointer lock).
SOMMELIER_BIN="/usr/local/bin/sommelier-gaming"
[ -x "$SOMMELIER_BIN" ] || SOMMELIER_BIN="sommelier"

# MALI_STEAM_DRI3=1 (experimental, see dmabuf-export/README.md): Xwayland runs
# glamor on Zink -> libmali with VK_LAYER_MALI_dmabuf_export, so X11 games get DRI3 and the
# WSI layer presents with zero CPU copy instead of the SHM copy. Only Xwayland gets this
# environment; Steam itself is started with the usual one (unset again in bash -c below).
XWL_ENV=(-u GALLIUM_DRIVER -u SOMMELIER_GLAMOR -u VN_DEBUG)
XWL_ARGS=()
if [ "${MALI_STEAM_DRI3:-0}" = 1 ]; then
  XWL_ENV+=(-u VTEST_SOCKET_NAME -u LIBGL_ALWAYS_SOFTWARE
            MESA_LOADER_DRIVER_OVERRIDE=zink MALI_DMABUF_EXPORT=1
            # sync: Zink waits for each submit before Xwayland hands the buffer to exo. These
            # dma-bufs carry no implicit fences, so without it exo can show a half-copied or
            # previous frame ("rollbacks" in Skyrim, 2026-11-25). Cost not measurable (vkmark).
            ZINK_DEBUG="${MALI_XWAYLAND_ZINK_DEBUG:-quiet,sync}"
            VK_DRIVER_FILES=/usr/local/lib/mali-native/mali_icd.json
            VK_ICD_FILENAMES=/usr/local/lib/mali-native/mali_icd.json
            VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers)
  # DRM render node for glamor/GBM: first one unless MALI_DRM_RENDER_NODE is set
  DRM_NODE="${MALI_DRM_RENDER_NODE:-$(ls /dev/dri/renderD* 2>/dev/null | head -n 1)}"
  XWL_ARGS=(--glamor --force-drm-device="${DRM_NODE:-/dev/dri/renderD128}")
  echo "test_steam_mali: Xwayland glamor on Zink/libmali (DRI3 zero-copy, experimental)" >&2
fi

# Controllers (Steam Input): Steam creates its virtual gamepad through /dev/uinput and Wine
# reads it through /dev/input/eventN; both are host nodes of groups the chroot user is not
# in. mali-pad-access.sh grants this user an ACL on them while Steam runs (it follows this
# process: exec keeps the PID). MALI_STEAM_PAD_ACCESS=0 disables it.
PAD_LIB="${MALI_PAD_ACCESS_LIB:-/usr/local/lib/mali-native/mali-pad-access.sh}"
if [ "${MALI_STEAM_PAD_ACCESS:-1}" = 1 ] && [ -r "$PAD_LIB" ]; then
  nohup sh "$PAD_LIB" --while $$ > /tmp/mali-pad-access.log 2>&1 &
fi

exec env "${XWL_ENV[@]}" "$SOMMELIER_BIN" \
  -X \
  "${XWL_ARGS[@]}" \
  --display=/run/chrome/wayland-0 \
  --noop-driver \
  --fullscreen-mode=plain \
  --direct-scale \
  --stable-scaling \
  --enable-xshape \
  --allow-xwayland-emulate-screen-pos-size \
  --only-client-can-exit-fullscreen \
  --application-id=org.chromium.arc.session.1 \
  --frame-color="#202020" \
  --enable-linux-dmabuf \
  --xwayland-path=/usr/bin/Xwayland \
  --xwayland-gl-driver-path=/usr/lib/dri \
  -- bash -c '
    export WAYLAND_DISPLAY=wayland-0
    unset MESA_LOADER_DRIVER_OVERRIDE ZINK_DEBUG MALI_DMABUF_EXPORT
    # With MALI_STEAM_DRI3=1 Xwayland has glamor, so GLX now exists (without glamor it did not:
    # Steam fell back to its own software paths). Steam GL clients (UI, SDL updater) then pick
    # Zink over DRI3 and break (pixmap_from_buffers BadAlloc -> Steam UI stalls, seen
    # 2026-11-25; LIBGL_DRI3_DISABLE does not help). Software GL for Steam itself; Vulkan games
    # are unaffected (the WSI layer does its own DRI3), mali-proton sets its own GL env.
    if [ "${MALI_STEAM_DRI3:-0}" = 1 ]; then export LIBGL_ALWAYS_SOFTWARE=1; fi
    export GALLIUM_DRIVER=virpipe
    export VTEST_SOCKET_NAME=/run/chrome/virgl_test_server
    export VK_DRIVER_FILES=/usr/local/lib/mali-native/mali_icd.json
    export VK_ICD_FILENAMES=/usr/local/lib/mali-native/mali_icd.json
    export VK_ADD_IMPLICIT_LAYER_PATH=/usr/local/lib/mali-native/layers
    # Disable Steam Fossilize implicit Vulkan layer (it interferes with
    # vulkan-wsi-layer VkSurfaceKHR wrapping -> VK_ERROR_OUT_OF_HOST_MEMORY).
    export DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1
    unset VN_DEBUG
    export PRESSURE_VESSEL_BWRAP=/usr/local/bubblepatch/bin/bwrap
    export PRESSURE_VESSEL_FILESYSTEMS_RW=/run/chrome/virgl_test_server:/run/chrome/wayland-0
    export LD_LIBRARY_PATH="$HOME/.local/share/Steam/steamrtarm64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    # Fix Steam publicbeta (1795048523) SIGSEGV in libSDL3_image -> png_create_info_struct:
    # steamui.so exports symbols from an embedded libpng 1.6.37 that interpose calls inside
    # the system libpng16.so.16 loaded later via dlopen. Preloading libpng16.so.16 keeps
    # libpng symbols consistent across the process.
    export LD_PRELOAD="libpng16.so.16${LD_PRELOAD:+:$LD_PRELOAD}"
    export SDL_VIDEODRIVER=wayland,x11
    export SDL_VIDEO_DRIVER=wayland,x11
    exec "$HOME/.local/share/Steam/steamrtarm64/steam" "$@"
  ' -- "$@"
