#!/bin/sh
# Builds Blender for aarch64 (no official Linux ARM64 build, not on Flathub/ALARM)
# against Arch Linux ARM system libraries, and installs it to /opt/blender.
#   sh blender/build-blender.sh [version]      (default 5.3.0)
# Needs (pacman): boost alembic libharu opensubdiv openvdb pugixml opencolorio
#   openimageio openshadinglanguage yaml-cpp vulkan-headers ceres-solver draco
#   manifold openxr jemalloc pystring python-cattrs openpgl eigen spirv-headers
#   sse2neon git-lfs mold libspnav   (+ cmake ninja python-numpy shaderc libepoxy ...)
# Not available on ALARM -> disabled: USD (needs pyside2), MaterialX, Embree,
# OpenImageDenoise; GPU compute backends (CUDA/HIP/oneAPI/OptiX) are irrelevant on Mali.
# ~15 GB of disk, 1-2 h on 8 cores (ninja -j6 to stay within 16 GB RAM).
set -e
VER="${1:-5.3.0}"
SRC="${BLENDER_SRC:-$HOME/src/blender}"
BUILD="${BLENDER_BUILD:-$HOME/src/blender-build}"
HERE=$(cd "$(dirname "$0")" && pwd)
if [ ! -d "$SRC/.git" ]; then
    GIT_LFS_SKIP_SMUDGE=1 git clone --depth 1 --branch "v$VER" https://projects.blender.org/blender/blender.git "$SRC"
    # Comparator arguments must be const for oneTBB parallel_sort (same patch as Arch's PKGBUILD)
    curl -sL https://github.com/blender/blender/commit/af82c3ca2d0f94978bc8b4178c623fbed9767068.patch \
        | (cd "$SRC" && patch -Np1)
    # Blender disables every implicit Vulkan layer except Khronos/AMD/Intel/NV/Mesa ones:
    # allow the Arm WSI layer (libmali has no WSI) and mali_compat.
    (cd "$SRC" && patch -Np1 -i "$HERE/blender-mali-vk-layers.patch")
    (cd "$SRC" && git lfs install --local && git lfs pull)
fi
# Release preset with the options it FORCEs ON but we cannot have.
PRESET="$BUILD/blender-mali.cmake"
mkdir -p "$BUILD"
cp "$SRC/build_files/cmake/config/blender_release.cmake" "$PRESET"
for o in WITH_EMBREE WITH_OPENIMAGEDENOISE WITH_USD WITH_HYDRA WITH_MATERIALX \
         WITH_CYCLES_DEVICE_METAL WITH_CYCLES_DEVICE_OPTIX WITH_CYCLES_CUDA_BINARIES \
         WITH_CYCLES_DEVICE_HIPRT WITH_CYCLES_HIP_BINARIES WITH_CYCLES_DEVICE_ONEAPI WITH_CYCLES_ONEAPI_BINARIES; do
    sed -i -E "s/^( *set\($o) +ON /\1 OFF /" "$PRESET"
done
PYVER=$(python -c 'import sys; print(f"{sys.version_info[0]}.{sys.version_info[1]}")')
cmake -S "$SRC" -B "$BUILD" -G Ninja -C "$PRESET" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/blender \
    -DWITH_INSTALL_PORTABLE=ON -DWITH_PYTHON_INSTALL=OFF -DPYTHON_VERSION="$PYVER" \
    -DWITH_DOC_MANPAGE=OFF `# its install(CODE ... DEPENDS) breaks with CMake 4.5` \
    -DWITH_OPENTIMELINEIO=OFF `# system OTIO API mismatch (OPENTIMELINEIO_VERSION_NS)` \
    -DWITH_LINKER_MOLD=ON -DWITH_CYCLES_OSL=ON -DWITH_VULKAN_BACKEND=ON \
    -DWITH_SYSTEM_GFLAGS=ON -DWITH_SYSTEM_GLOG=ON
nice -n 10 ninja -C "$BUILD" -j"${JOBS:-6}"
sudo ninja -C "$BUILD" install
sudo install -m 755 "$HERE/mali-blender" /usr/local/bin/mali-blender
echo "OK: /opt/blender/blender, launcher /usr/local/bin/mali-blender [--vulkan (default)|--opengl]"
