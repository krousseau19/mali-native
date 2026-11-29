#!/bin/sh
# Builds libVkLayer_mali_compat.so into compat-layer/build/ (does not install).
#   sh compat-layer/build.sh            -> build/libVkLayer_mali_compat.so
# Vulkan-Headers v1.4.304: cloned to ~/src if missing (tools/lib.sh, VULKAN_HEADERS=...).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../tools/lib.sh"
ensure_vkh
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
