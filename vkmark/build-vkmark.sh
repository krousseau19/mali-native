#!/bin/sh
# Builds vkmark (master, contains fix adf1aa3) and installs it into ~/.local
# Usage: sh vkmark/build-vkmark.sh [work_dir]
set -e
W="${1:-$HOME/src/vkmark-build}"; mkdir -p "$W"; cd "$W"
[ -d vkmark ] || git clone https://github.com/vkmark/vkmark.git
[ -d vkh ] || git clone --depth 1 --branch v1.4.304 https://github.com/KhronosGroup/Vulkan-Headers.git vkh
P="$W/vkprefix"; mkdir -p "$P/share/vulkan" "$P/pc"
ln -sfn "$W/vkh/registry" "$P/share/vulkan/registry"; ln -sfn "$W/vkh/include" "$P/include"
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
CXXFLAGS="-I$W/vkh/include" PKG_CONFIG_PATH="$P/pc" meson setup build --prefix="$HOME/.local" --buildtype=release
ninja -C build && meson install -C build
echo "OK: $(command -v vkmark)  (try: mali-vk vkmark)"
