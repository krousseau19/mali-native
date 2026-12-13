#!/bin/bash
# Performance measurements of the native Mali stack (reproducible, ~1 min).
#   tools/run-bench.sh            installed layers
#   tools/run-bench.sh --repo     repository layers (build/ if present, else tracked files)
# Builds in a temporary directory:
#   benchmarks/membw/membw.c                   CPU<->GPU bandwidth per memory type, submit latency
#   benchmarks/membw/framecopy.c               CPU cost of copying a 1080p frame (games' SHM path)
#   compat-layer/tests/perf/bc_upload_perf.cpp vkQueueSubmit time for 16 BC3 2048^2 textures
# bc_upload_perf needs upstream etcpak's BC encoders; etcpak and Vulkan-Headers are cloned
# to ~/src if missing (tools/lib.sh, ETCPAK=... / VULKAN_HEADERS=...).
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
. "$REPO/tools/lib.sh"
ensure_vkh
ICD=/usr/local/lib/mali-native/mali_icd.json
B=$(mktemp -d /tmp/mali-bench.XXXXXX)
trap 'rm -rf "$B"' EXIT

L=/usr/local/lib/mali-native/layers
if [ "${1:-}" = "--repo" ]; then
    L=$B/layers; mkdir -p "$L"
    cp /usr/local/lib/mali-native/layers/*.json "$L/"
    for c in compat-layer:libVkLayer_mali_compat.so wsi:libVkLayer_window_system_integration.so; do
        d=${c%%:*}; f=${c#*:}
        if [ -f "$REPO/$d/build/$f" ]; then cp "$REPO/$d/build/$f" "$L/"; else cp "$REPO/$d/$f" "$L/"; fi
    done
fi
echo "layers: $L"
ensure_etcpak
gcc -O2 -I"$VKH/include" -o "$B/membw" "$REPO/benchmarks/membw/membw.c" -lvulkan
gcc -O2 -I"$VKH/include" -o "$B/framecopy" "$REPO/benchmarks/membw/framecopy.c" -lvulkan -lpthread
g++ -O2 -std=c++17 -w -I"$VKH/include" -I"$ETCPAK" -o "$B/bc_upload_perf" "$REPO/compat-layer/tests/perf/bc_upload_perf.cpp" \
    "$ETCPAK/ProcessDxtc.cpp" "$ETCPAK/bc7enc.cpp" "$ETCPAK/Tables.cpp" "$ETCPAK/ProcessRGB.cpp" "$ETCPAK/Dither.cpp" -lvulkan -lpthread

VK="env VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD VK_ADD_IMPLICIT_LAYER_PATH=$L"
echo; echo "== bandwidth / latency (membw 64 MiB)"
$VK "$B/membw" 64 2>/dev/null | grep -v "^mali-compat"
echo; echo "== copy of one 1080p frame (SHM path)"
$VK "$B/framecopy" 2>/dev/null | grep type
echo; echo "== BC upload (16 x BC3 2048^2, GPU compute decode)"
$VK MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=0 MALI_COMPAT_BC_GPU_DECODE=1 "$B/bc_upload_perf" 16 2>&1 | grep "^submit"
echo; echo "== BC upload (16 x BC3 2048^2, CPU decode)"
$VK MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=0 MALI_COMPAT_BC_GPU_DECODE=0 "$B/bc_upload_perf" 16 2>&1 | grep "^submit"
echo; echo "== BC upload (16 x BC3 2048^2, ETC2 transcoding)"
$VK MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=1 "$B/bc_upload_perf" 16 2>&1 | grep "^submit"
