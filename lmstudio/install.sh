#!/bin/sh
# Installs the LM Studio "Vulkan (native Mali)" runtime and launchers.
#   sh lmstudio/install.sh
# Prerequisites:
#   - LM Studio AppImage extracted to ~/Applications/lmstudio (AppRun inside);
#   - LM Studio has downloaded its CPU runtime llama.cpp-linux-arm64-$LMS_VER once
#     (start it once with lmstudio-venus.sh, Developer > Runtimes);
#   - the native Mali stack (tools/install.sh all) for mali-vk.
# Environment overrides (for testing): LMS_VER (2.82.0), LMS_BACKENDS, LMS_APPS.
# libggml-vulkan.so.orig = llama.cpp b12665 (commit 1094646c1, the one used by runtime
# 2.82.0) built with -DGGML_VULKAN=ON -DGGML_BACKEND_DL=ON. Another runtime version
# needs a matching llama.cpp build (see lmstudio/README.md).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VER="${LMS_VER:-2.82.0}"
BACKENDS="${LMS_BACKENDS:-$HOME/.lmstudio/extensions/backends}"
APPS="${LMS_APPS:-$HOME/Applications}"
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
CPU="$BACKENDS/llama.cpp-linux-arm64-$VER"
DST="$BACKENDS/llama.cpp-linux-arm64-vulkan-mali-$VER"

[ -x "$CPU/llama-server" ] || { echo "missing $CPU (let LM Studio download its CPU runtime $VER first)"; exit 1; }
for t in patchelf gcc g++ python3; do command -v $t >/dev/null || { echo "missing tool: $t"; exit 1; }; done
if [ ! -f "$VKH/include/vulkan/vulkan.h" ]; then
    mkdir -p "$(dirname "$VKH")"
    git clone -q --depth 1 --branch v1.4.304 https://github.com/KhronosGroup/Vulkan-Headers.git "$VKH"
fi

# 1. Runtime = copy of the official CPU runtime + Vulkan backend + shim
rm -rf "$DST"
cp -a "$CPU" "$DST"
install -m 755 "$HERE/libggml-vulkan.so.orig" "$DST/libggml-vulkan.so"
patchelf --replace-needed libggml-base.so.1 libggml-base.so --set-rpath '$ORIGIN' "$DST/libggml-vulkan.so"
gcc -O2 -fPIC -shared -o "$DST/libvkshim.so" "$HERE/vkshim.c" -ldl
mv "$DST/llama-server" "$DST/llama-server.real"
install -m 755 "$HERE/llama-server" "$DST/llama-server"

# 2. Manifests: new runtime name, libggml-vulkan.so listed as an artifact
python3 -I - "$DST" <<'PY'
import json, sys, os
d = sys.argv[1]
def rw(name, fn):
    p = os.path.join(d, name)
    j = json.load(open(p)); fn(j)
    json.dump(j, open(p, "w"), indent=2)
def manifest(j):
    j["name"] = "llama.cpp-linux-arm64-vulkan-mali"
def artifacts(j):
    lst = next(v for v in j.values() if isinstance(v, list))
    if not any(a.get("relative_path") == "libggml-vulkan.so" for a in lst):
        lst.append({"relative_path": "libggml-vulkan.so", "executable": False})
def display(j):
    for entry in j:
        e = entry[1]
        e["displayName"] = "Vulkan llama.cpp (native Mali, local build)"
        e["description"] = "llama.cpp b12665 + locally built libggml-vulkan"
rw("backend-manifest.json", manifest)
rw("engine-protocol-server-artifacts.json", artifacts)
rw("display-data.json", display)
PY

# 3. UI GPU detection shim + launchers
mkdir -p "$APPS/lmstudio-shims"
g++ -O2 -std=c++17 -fPIC -shared -fvisibility=hidden -Wno-invalid-offsetof -I"$VKH/include" \
    -o "$APPS/lmstudio-shims/libgpushim.so" "$HERE/gpushim.cpp" -ldl
install -m 755 "$HERE/lmstudio-mali.sh" "$HERE/lmstudio-venus.sh" "$APPS/"

echo "OK runtime: $DST"
echo "   launchers: $APPS/lmstudio-mali.sh (native Mali), $APPS/lmstudio-venus.sh (Venus)"
echo "   then select it: lms runtime select llama.cpp-linux-arm64-vulkan-mali@$VER"
