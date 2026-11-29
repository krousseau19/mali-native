#!/bin/sh
# Builds libggml-vulkan.so, llama.cpp's Vulkan backend, at the llama.cpp commit LM Studio's
# own CPU runtime was built from (the backend must match that runtime's libggml-base.so).
# Only the ggml-vulkan target is built. Called by lmstudio/install.sh when the library
# for that commit is not built yet.
#   sh lmstudio/build-ggml-vulkan.sh <commit> <output .so>
# Sources go to $LLAMA_BUILD_DIR (~/src/llama.cpp-lms): llama.cpp (blobless clone),
# Vulkan-Headers v1.4.369 and SPIRV-Headers fb13794 (installed into a private prefix;
# llama.cpp needs newer headers than the 1.4.304 used by the layers).
# The backend has no CPU-specific code (GPU shaders are SPIR-V, compiled by libmali at
# run time), so GGML_NATIVE is off: the result runs on any ARM64 CPU.
set -e
COMMIT=${1:?usage: build-ggml-vulkan.sh <llama.cpp commit> <output .so>}
OUT=${2:?usage: build-ggml-vulkan.sh <llama.cpp commit> <output .so>}
W="${LLAMA_BUILD_DIR:-$HOME/src/llama.cpp-lms}"
for t in git cmake ninja glslc; do command -v $t >/dev/null || { echo "missing tool: $t"; exit 1; }; done
mkdir -p "$W"
P="$W/prefix"

# Headers (header-only installs into $P)
if [ ! -f "$P/include/vulkan/vulkan_core.h" ] || ! grep -q 'define VK_HEADER_VERSION 369$' "$P/include/vulkan/vulkan_core.h"; then
    rm -rf "$W/Vulkan-Headers"
    git clone -q --depth 1 --branch v1.4.369 https://github.com/KhronosGroup/Vulkan-Headers.git "$W/Vulkan-Headers"
    cmake -S "$W/Vulkan-Headers" -B "$W/Vulkan-Headers/build" -DCMAKE_INSTALL_PREFIX="$P" >/dev/null
    cmake --install "$W/Vulkan-Headers/build" >/dev/null
fi
if [ ! -d "$P/share/cmake/SPIRV-Headers" ]; then
    rm -rf "$W/SPIRV-Headers"
    git clone -q --filter=blob:none https://github.com/KhronosGroup/SPIRV-Headers.git "$W/SPIRV-Headers"
    git -C "$W/SPIRV-Headers" checkout -q fb13794
    cmake -S "$W/SPIRV-Headers" -B "$W/SPIRV-Headers/build" -DCMAKE_INSTALL_PREFIX="$P" -DSPIRV_HEADERS_ENABLE_TESTS=OFF >/dev/null
    cmake --install "$W/SPIRV-Headers/build" >/dev/null
fi

# llama.cpp at the pinned commit (blobless: only the files of the commits checked out)
S="$W/llama.cpp"
[ -d "$S/.git" ] || git clone -q --filter=blob:none https://github.com/ggml-org/llama.cpp.git "$S"
git -C "$S" cat-file -e "$COMMIT^{commit}" 2>/dev/null || git -C "$S" fetch -q origin
git -C "$S" checkout -q -f "$COMMIT"

# The user's CFLAGS/CXXFLAGS (e.g. -march=native) must not leak into the build.
B="$W/build-$COMMIT"
PFX="-ffile-prefix-map=$S=llama.cpp"
env -u CFLAGS -u CXXFLAGS cmake -S "$S" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$P" -DCMAKE_C_FLAGS="$PFX" -DCMAKE_CXX_FLAGS="$PFX" \
    -DGGML_VULKAN=ON -DGGML_BACKEND_DL=ON -DGGML_NATIVE=OFF \
    -DLLAMA_CURL=OFF -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF \
    -DLLAMA_BUILD_TOOLS=OFF -DLLAMA_BUILD_SERVER=OFF >/dev/null
nice -n 10 env -u CFLAGS -u CXXFLAGS ninja -C "$B" ggml-vulkan
mkdir -p "$(dirname "$OUT")"
cp "$B/bin/libggml-vulkan.so" "$OUT"
echo "OK $OUT (llama.cpp $COMMIT)"
