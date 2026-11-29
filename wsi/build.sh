#!/bin/sh
# Builds libVkLayer_window_system_integration.so into wsi/build/ (does not install).
# Source: Sky1-Linux/vulkan-wsi-layer @ ce919e2 + the patches in this directory, in order:
#   chromeos-exo-wl-compositor-v3.patch, chromeos-exo-mailbox.patch, chromeos-shm-cached.patch,
#   chromeos-dri3-vsync.patch, chromeos-maint1-present-mode-init.patch, chromeos-x11-resize-suboptimal.patch
# Vulkan-Headers v1.4.304 (cloned to ~/src if missing, or VULKAN_HEADERS=...).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REV=ce919e2
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
SRC="$HERE/build/vulkan-wsi-layer"
if [ ! -f "$VKH/include/vulkan/vulkan.h" ]; then
    mkdir -p "$(dirname "$VKH")"
    git clone -q --depth 1 --branch v1.4.304 https://github.com/KhronosGroup/Vulkan-Headers.git "$VKH"
fi
mkdir -p "$HERE/build"
if [ ! -d "$SRC/.git" ]; then
    git clone -q https://github.com/Sky1-Linux/vulkan-wsi-layer.git "$SRC"
fi
cd "$SRC"
git checkout -q -f "$REV"
git clean -q -fdx -e build
for p in chromeos-exo-wl-compositor-v3.patch chromeos-exo-mailbox.patch chromeos-shm-cached.patch chromeos-dri3-vsync.patch chromeos-maint1-present-mode-init.patch chromeos-x11-resize-suboptimal.patch; do
    git apply "$HERE/$p"
done
# -ffile-prefix-map: no build path in the binary (log messages embed __FILE__) -> reproducible
PFX="-ffile-prefix-map=$SRC=vulkan-wsi-layer"
cmake -G Ninja -S . -B build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="$PFX" -DCMAKE_CXX_FLAGS="$PFX" \
    -DVULKAN_CXX_INCLUDE="$VKH/include" -DBUILD_WSI_X11=ON -DBUILD_WSI_WAYLAND=ON \
    -DBUILD_WSI_HEADLESS=OFF -DSELECT_EXTERNAL_ALLOCATOR=dma_buf_heaps \
    -DWSIALLOC_MEMORY_HEAP_NAME=system -DENABLE_WAYLAND_FIFO_PRESENTATION_THREAD=ON >/dev/null
ninja -C build >/dev/null
cp build/libVkLayer_window_system_integration.so "$HERE/build/"
echo "OK $HERE/build/libVkLayer_window_system_integration.so $(sha256sum "$HERE/build/libVkLayer_window_system_integration.so" | cut -c1-16)"
