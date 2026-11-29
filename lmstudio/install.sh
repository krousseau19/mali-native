#!/bin/sh
# Installs the LM Studio "Vulkan (native Mali)" runtime and launchers.
#   sh lmstudio/install.sh
# Prerequisites:
#   - LM Studio AppImage extracted to ~/Applications/lmstudio (AppRun inside);
#   - LM Studio has downloaded its CPU runtime llama.cpp-linux-arm64-$LMS_VER once
#     (start it once with lmstudio-venus.sh, Developer > Runtimes);
#   - the native Mali stack (tools/install.sh all) for mali-vk.
# Environment overrides (for testing): LMS_VER (2.82.0), LMS_BACKENDS, LMS_APPS.
# The Vulkan backend (libggml-vulkan.so) is built from llama.cpp at the commit LM Studio's
# runtime was built from (lmstudio/build-ggml-vulkan.sh, ~10 min the first time, then kept
# in ~/src/llama.cpp-lms). Another runtime version: LLAMA_COMMIT=<its llama.cpp commit>.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VER="${LMS_VER:-2.82.0}"
BACKENDS="${LMS_BACKENDS:-$HOME/.lmstudio/extensions/backends}"
APPS="${LMS_APPS:-$HOME/Applications}"
CPU="$BACKENDS/llama.cpp-linux-arm64-$VER"
case "$VER" in
    2.82.0) DEF_COMMIT=1094646c1 ;;     # llama.cpp b12665
    *)      DEF_COMMIT="" ;;
esac
COMMIT="${LLAMA_COMMIT:-$DEF_COMMIT}"
[ -n "$COMMIT" ] || { echo "runtime $VER: set LLAMA_COMMIT to the llama.cpp commit it was built from (lmstudio/README.md)"; exit 1; }
LIB="${LLAMA_BUILD_DIR:-$HOME/src/llama.cpp-lms}/libggml-vulkan-$COMMIT.so"
DST="$BACKENDS/llama.cpp-linux-arm64-vulkan-mali-$VER"

[ -x "$CPU/llama-server" ] || { echo "missing $CPU (let LM Studio download its CPU runtime $VER first)"; exit 1; }
for t in patchelf gcc g++ python3 git cmake ninja glslc; do command -v $t >/dev/null || { echo "missing tool: $t"; exit 1; }; done
. "$HERE/../tools/lib.sh"
ensure_vkh

# 1. Vulkan backend (built once per llama.cpp commit)
[ -f "$LIB" ] || sh "$HERE/build-ggml-vulkan.sh" "$COMMIT" "$LIB"

# 2. Runtime = copy of the official CPU runtime + Vulkan backend + shim
rm -rf "$DST"
cp -a "$CPU" "$DST"
install -m 755 "$LIB" "$DST/libggml-vulkan.so"
# LM Studio ships libggml-base.so without a version suffix; load ours next to it.
BASE_NEEDED=$(patchelf --print-needed "$DST/libggml-vulkan.so" | grep '^libggml-base')
patchelf --replace-needed "$BASE_NEEDED" libggml-base.so --set-rpath '$ORIGIN' "$DST/libggml-vulkan.so"
gcc -O2 -fPIC -shared -o "$DST/libvkshim.so" "$HERE/vkshim.c" -ldl
mv "$DST/llama-server" "$DST/llama-server.real"
install -m 755 "$HERE/llama-server" "$DST/llama-server"

# 3. Manifests: new runtime name, libggml-vulkan.so listed as an artifact
python3 -I - "$DST" "$COMMIT" <<'PY'
import json, sys, os
d, commit = sys.argv[1], sys.argv[2]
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
        e["description"] = "llama.cpp runtime + libggml-vulkan built locally from llama.cpp " + commit
rw("backend-manifest.json", manifest)
rw("engine-protocol-server-artifacts.json", artifacts)
rw("display-data.json", display)
PY

# 4. UI GPU detection shim + launchers
mkdir -p "$APPS/lmstudio-shims"
g++ -O2 -std=c++17 -fPIC -shared -fvisibility=hidden -Wno-invalid-offsetof -I"$VKH/include" \
    -o "$APPS/lmstudio-shims/libgpushim.so" "$HERE/gpushim.cpp" -ldl
install -m 755 "$HERE/lmstudio-mali.sh" "$HERE/lmstudio-venus.sh" "$APPS/"

echo "OK runtime: $DST"
echo "   launchers: $APPS/lmstudio-mali.sh (native Mali), $APPS/lmstudio-venus.sh (Venus)"
echo "   then select it: lms runtime select llama.cpp-linux-arm64-vulkan-mali@$VER"
