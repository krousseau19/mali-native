#!/bin/sh
# Builds vkmark 83a128d (master of 2025-09-08, contains fix adf1aa3) and installs it into ~/.local
# Usage: sh vkmark/build-vkmark.sh [work_dir]
set -e
REV=83a128d
. "$(cd "$(dirname "$0")" && pwd)/../tools/lib.sh"
ensure_vkh   # Vulkan-Headers v1.4.304 (1.4.33x break vkmark's vulkan.hpp code)
W="${1:-$HOME/src/vkmark-build}"; mkdir -p "$W"; cd "$W"
[ -d vkmark ] || git clone https://github.com/vkmark/vkmark.git
git -C vkmark checkout -q "$REV"
P="$W/vkprefix"; mkdir -p "$P/share/vulkan" "$P/pc"
ln -sfn "$VKH/registry" "$P/share/vulkan/registry"; ln -sfn "$VKH/include" "$P/include"
cat > "$P/pc/vulkan.pc" <<PC
prefix=$P
includedir=\${prefix}/include
libdir=/usr/lib
Name: Vulkan-Loader
Description: Vulkan Loader
Version: 1.4.304
Libs: -L\${libdir} -lvulkan
Cflags: -I\${includedir}
PC
cd vkmark; rm -rf build
CXXFLAGS="-I$VKH/include" PKG_CONFIG_PATH="$P/pc" meson setup build --prefix="$HOME/.local" --buildtype=release
ninja -C build && meson install -C build
echo "OK: $(command -v vkmark)  (try: mali-vk vkmark)"
