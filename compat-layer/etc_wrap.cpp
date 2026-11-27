// Thin C ABI over etcpak (BSD-3, https://github.com/wolfpld/etcpak) for VK_LAYER_mali_compat.
#include <stdint.h>
#include <stddef.h>
#include "ProcessRGB.hpp"
extern "C" {
__attribute__((visibility("hidden"))) void etcw_etc2_rgb(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width) { CompressEtc2Rgb(src, dst, blocks, width, true); }
__attribute__((visibility("hidden"))) void etcw_etc2_rgba(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width) { CompressEtc2Rgba(src, dst, blocks, width, true); }
__attribute__((visibility("hidden"))) void etcw_eac_r(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width) { CompressEacR(src, dst, blocks, width); }
__attribute__((visibility("hidden"))) void etcw_eac_rg(const uint32_t *src, uint64_t *dst, uint32_t blocks, size_t width) { CompressEacRg(src, dst, blocks, width); }
}
