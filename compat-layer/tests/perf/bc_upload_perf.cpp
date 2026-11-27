// bc_upload_perf: vkQueueSubmit time for a game-like BC texture upload
// (BC data in a HOST_VISIBLE|HOST_COHERENT buffer -> vkCmdCopyBufferToImage), through
// VK_LAYER_mali_compat (MALI_COMPAT_EMULATE_BC=1 MALI_COMPAT_BC_TRANSCODE=1).
// Usage: bc_upload_perf [textures=16] [size=2048]
// Build : g++ -O2 -I<etcpak upstream> bc_upload_perf.cpp ProcessDxtc.cpp Tables.cpp ProcessRGB.cpp Dither.cpp bc7enc.cpp -lvulkan
#include <vulkan/vulkan.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "ProcessDxtc.hpp"
#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s = %d\n", #x, r_); exit(2); } } while (0)
int main(int argc, char **argv) {
    const uint32_t W = argc > 2 ? atoi(argv[2]) : 2048, H = W, N = argc > 1 ? atoi(argv[1]) : 16, bw = W / 4, bh = H / 4;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ii.pApplicationInfo = &app; VkInstance in; CK(vkCreateInstance(&ii, 0, &in));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(in, &n, &pd);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float pr = 1; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueCount = 1; qi.pQueuePriorities = &pr;
    VkPhysicalDeviceFeatures en{}; en.textureCompressionBC = VK_TRUE;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi; di.pEnabledFeatures = &en;
    VkDevice dev; CK(vkCreateDevice(pd, &di, 0, &dev)); VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
    // "realistic" source image: gradients + noise + patterns, encoded as BC3
    std::vector<uint32_t> img(W * H); uint32_t s = 1;
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) { s = s * 1664525u + 1013904223u; uint32_t nz = s >> 27;
        uint8_t r = (uint8_t)(x * 255 / W) ^ nz, g = (uint8_t)(128 + 100 * sinf(x * 0.02f + y * 0.03f)), b = (uint8_t)(y * 255 / H), a = (uint8_t)(((x / 64) ^ (y / 64)) & 1 ? 255 : 128);
        img[y * W + x] = r | (g << 8) | (b << 16) | ((uint32_t)a << 24); }
    size_t tex = (size_t)bw * bh * 16;
    std::vector<uint64_t> bc(tex / 8);
    for (uint32_t by = 0; by < bh; by++) CompressBc3(img.data() + by * 4 * W, bc.data() + by * bw * 2, bw, W);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = tex * N; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer buf; CK(vkCreateBuffer(dev, &bi, 0, &buf)); VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
    uint32_t ty = 0; for (; ty < mp.memoryTypeCount; ty++) if ((mr.memoryTypeBits >> ty & 1) && (mp.memoryTypes[ty].propertyFlags & 6) == 6) break;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = mr.size; ai.memoryTypeIndex = ty;
    VkDeviceMemory bm; CK(vkAllocateMemory(dev, &ai, 0, &bm)); CK(vkBindBufferMemory(dev, buf, bm, 0));
    uint8_t *p; CK(vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&p));
    for (uint32_t i = 0; i < N; i++) memcpy(p + i * tex, bc.data(), tex);
    std::vector<VkImage> ims(N);
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; ic.imageType = VK_IMAGE_TYPE_2D; ic.format = VK_FORMAT_BC3_UNORM_BLOCK; ic.extent = {W, H, 1};
    ic.mipLevels = 1; ic.arrayLayers = 1; ic.samples = VK_SAMPLE_COUNT_1_BIT; ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    for (auto &im : ims) { CK(vkCreateImage(dev, &ic, 0, &im)); VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, im, &r);
        uint32_t t = 0; while (!(r.memoryTypeBits >> t & 1)) t++; VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; a.allocationSize = r.size; a.memoryTypeIndex = t;
        VkDeviceMemory m; CK(vkAllocateMemory(dev, &a, 0, &m)); CK(vkBindImageMemory(dev, im, m, 0)); }
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; VkCommandPool pool; CK(vkCreateCommandPool(dev, &pc, 0, &pool));
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; ca.commandPool = pool; ca.commandBufferCount = 1; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &ca, &cb));
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence f; CK(vkCreateFence(dev, &fc, 0, &f));
    for (int rep = 0; rep < 3; rep++) {
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb, &b));
        for (uint32_t i = 0; i < N; i++) {
            VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; ib.image = ims[i]; ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}; ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &ib);
            VkBufferImageCopy r{}; r.bufferOffset = i * tex; r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = {W, H, 1};
            vkCmdCopyBufferToImage(cb, buf, ims[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        auto t0 = std::chrono::steady_clock::now(); CK(vkQueueSubmit(q, 1, &si, f));
        double ms = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1e3;
        CK(vkWaitForFences(dev, 1, &f, 1, UINT64_MAX)); CK(vkResetFences(dev, 1, &f)); CK(vkResetCommandBuffer(cb, 0));
        printf("submit %d : %u textures BC3 %ux%u (%.0f Mtexels) -> vkQueueSubmit %.0f ms (%.0f Mtexels/s)\n", rep, N, W, H, N * W * H / 1e6, ms, N * W * H / 1e3 / ms);
    }
    vkDeviceWaitIdle(dev); return 0;
}
