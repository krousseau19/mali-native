#!/bin/sh
# Builds libVkLayer_MALI_dmabuf_export.so into dmabuf-export/build/ (does not install).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
mkdir -p "$HERE/build"
gcc -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -I"$VKH/include" \
    -ffile-prefix-map="$HERE"=dmabuf-export \
    -o "$HERE/build/libVkLayer_MALI_dmabuf_export.so" "$HERE/dmabuf_export_layer.c" -lpthread
echo "OK $HERE/build/libVkLayer_MALI_dmabuf_export.so $(sha256sum "$HERE/build/libVkLayer_MALI_dmabuf_export.so" | cut -c1-16)"
