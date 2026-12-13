#!/bin/sh
# Builds libVkLayer_mali_compat.so into compat-layer/build/ (does not install).
#   sh compat-layer/build.sh            -> build/libVkLayer_mali_compat.so
# Vulkan-Headers v1.4.304: cloned to ~/src if missing (tools/lib.sh, VULKAN_HEADERS=...).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/../tools/lib.sh"
ensure_vkh
ensure_etcpak   # ETC2/EAC encoder (ProcessRGB, Tables, Dither), BSD-3
ensure_bcdec    # BC decoder, MIT / public domain
B="$HERE/build"
mkdir -p "$B"
cd "$HERE"
# -ffile-prefix-map: paths embedded by asserts stay "etcpak/..." / "bcdec.h" -> reproducible
for f in "$ETCPAK/ProcessRGB.cpp" "$ETCPAK/Tables.cpp" "$ETCPAK/Dither.cpp" etc_wrap.cpp; do
    o="$B/$(basename "${f%.cpp}").o"
    [ "$o" -nt "$f" ] || g++ -O3 -fPIC -fvisibility=hidden -std=c++17 -Wno-shift-overflow -I"$ETCPAK" \
        -ffile-prefix-map="$ETCPAK"=etcpak -c "$f" -o "$o"
done
ar rcs "$B/libetcw.a" "$B/ProcessRGB.o" "$B/Tables.o" "$B/Dither.o" "$B/etc_wrap.o"
glslc -O bc_decode.comp -o "$B/bc_decode.spv"
python3 - "$B/bc_decode.spv" "$B/bc_decode_spv.h" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
assert len(data) % 4 == 0
words = struct.unpack("<%dI" % (len(data) // 4), data)
with open(sys.argv[2], "w") as out:
    out.write("static const uint32_t g_bc_decode_spv[] = {\n")
    for i in range(0, len(words), 8):
        out.write("    " + ", ".join("0x%08xu" % w for w in words[i:i+8]) + ",\n")
    out.write("};\n")
PY
rm -f "$B/mali_compat_layer.o" "$B/libVkLayer_mali_compat.so"
gcc -O2 -Wall -Wextra -fsigned-char -fPIC -fvisibility=hidden -I"$VKH/include" -I"$BCDEC" -I"$B" -ffile-prefix-map="$BCDEC/"= -I. -c mali_compat_layer.c -o "$B/mali_compat_layer.o"
g++ -shared -fPIC -Wl,--no-undefined -static-libstdc++ -static-libgcc \
    -o "$B/libVkLayer_mali_compat.so" "$B/mali_compat_layer.o" "$B/libetcw.a" -lpthread
echo "OK $B/libVkLayer_mali_compat.so $(sha256sum "$B/libVkLayer_mali_compat.so" | cut -c1-16)"
