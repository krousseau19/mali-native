#!/bin/sh
# Builds libVkLayer_MALI_dmabuf_export.so into dmabuf-export/build/ (does not install).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../tools/lib.sh"
ensure_vkh
mkdir -p "$HERE/build"
gcc -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -I"$VKH/include" \
    -ffile-prefix-map="$HERE"=dmabuf-export \
    -o "$HERE/build/libVkLayer_MALI_dmabuf_export.so" "$HERE/dmabuf_export_layer.c" -lpthread
echo "OK $HERE/build/libVkLayer_MALI_dmabuf_export.so $(sha256sum "$HERE/build/libVkLayer_MALI_dmabuf_export.so" | cut -c1-16)"
