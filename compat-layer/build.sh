#!/bin/sh
# Builds libVkLayer_mali_compat.so into compat-layer/build/ (does not install).
#   sh compat-layer/build.sh            -> build/libVkLayer_mali_compat.so
# Vulkan-Headers v1.4.304 (1.4.33x headers break other builds): cloned automatically
# to ~/src/Vulkan-Headers-1.4.304 if missing (VULKAN_HEADERS=... to use another copy).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
if [ ! -f "$VKH/include/vulkan/vulkan.h" ]; then
    mkdir -p "$(dirname "$VKH")"
    git clone -q --depth 1 --branch v1.4.304 https://github.com/KhronosGroup/Vulkan-Headers.git "$VKH"
fi
B="$HERE/build"
mkdir -p "$B"
cd "$HERE"
for f in etcpak/ProcessRGB.cpp etcpak/Tables.cpp etcpak/Dither.cpp etc_wrap.cpp; do
    o="$B/$(basename "${f%.cpp}").o"
    [ "$o" -nt "$f" ] || g++ -O3 -fPIC -fvisibility=hidden -std=c++17 -Wno-shift-overflow -Ietcpak -c "$f" -o "$o"
done
ar rcs "$B/libetcw.a" "$B/ProcessRGB.o" "$B/Tables.o" "$B/Dither.o" "$B/etc_wrap.o"
rm -f "$B/mali_compat_layer.o" "$B/libVkLayer_mali_compat.so"
gcc -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I"$VKH/include" -I. -c mali_compat_layer.c -o "$B/mali_compat_layer.o"
g++ -shared -fPIC -Wl,--no-undefined -static-libstdc++ -static-libgcc \
    -o "$B/libVkLayer_mali_compat.so" "$B/mali_compat_layer.o" "$B/libetcw.a" -lpthread
echo "OK $B/libVkLayer_mali_compat.so $(sha256sum "$B/libVkLayer_mali_compat.so" | cut -c1-16)"
