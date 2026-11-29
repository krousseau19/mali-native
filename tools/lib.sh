# tools/lib.sh -- sourced by the build, test and install scripts (not executable).
# Pinned external sources, cloned on first use into ~/src (override with the variables).

# Vulkan-Headers v1.4.304: 1.4.33x headers break vkmark's vulkan.hpp code and other builds.
VKH="${VULKAN_HEADERS:-$HOME/src/Vulkan-Headers-1.4.304}"
ensure_vkh() {
    [ -f "$VKH/include/vulkan/vulkan.h" ] && return 0
    mkdir -p "$(dirname "$VKH")"
    git clone -q --depth 1 --branch v1.4.304 https://github.com/KhronosGroup/Vulkan-Headers.git "$VKH"
}

# Upstream etcpak 3d716e1: its ETC2/EAC encoder is built into the compat layer
# (ProcessRGB/Tables/Dither), its BC encoders are used by the BC tests and benchmarks.
ETCPAK="${ETCPAK:-$HOME/src/etcpak}"
ensure_etcpak() {
    [ -f "$ETCPAK/ProcessDxtc.cpp" ] && return 0
    git clone -q https://github.com/wolfpld/etcpak.git "$ETCPAK" && git -C "$ETCPAK" checkout -q 3d716e1
}

# bcdec 80859ed (single-header BC decoder, MIT / public domain): BC emulation of the
# compat layer and the BC tests.
BCDEC="${BCDEC:-$HOME/src/bcdec}"
ensure_bcdec() {
    [ -d "$BCDEC/.git" ] || git clone -q https://github.com/iOrange/bcdec.git "$BCDEC" || return 1
    [ "$(git -C "$BCDEC" rev-parse HEAD)" = "$(git -C "$BCDEC" rev-parse -q --verify '80859ed^{commit}')" ] ||
        git -C "$BCDEC" checkout -q 80859ed
}
