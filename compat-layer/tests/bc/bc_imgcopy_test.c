#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags f) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & f) == f)
            return i;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if (bits >> i & 1)
            return i;
    return 0;
}

static void mkbuf(VkDeviceSize sz, VkBufferUsageFlags u, VkBuffer *b, VkDeviceMemory *m, void **p) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz, .usage = u };
    CK(vkCreateBuffer(dev, &bi, 0, b));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, *b, &r);
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = r.size,
        .memoryTypeIndex = mtype(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
    };
    CK(vkAllocateMemory(dev, &ai, 0, m));
    CK(vkBindBufferMemory(dev, *b, *m, 0));
    CK(vkMapMemory(dev, *m, 0, VK_WHOLE_SIZE, 0, p));
}

int main(void) {
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst;
    CK(vkCreateInstance(&ici, 0, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    float pr = 1.0f;
    VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
    VkPhysicalDeviceFeatures en = { .textureCompressionBC = VK_TRUE };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .pEnabledFeatures = &en };
    CK(vkCreateDevice(pd, &dci, 0, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &cpi, 0, &pool));
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &cai, &cb));

    struct { VkFormat raw_fmt, bc_fmt; const char *name; int bb, kind; } cases[] = {
        { VK_FORMAT_R32G32_UINT, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "R32G32->BC1", 8, 1 },
        { VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_BC7_UNORM_BLOCK, "R32G32B32A32->BC7", 16, 7 },
    };

    const uint32_t W = 70, H = 38, BW = (W + 3) / 4, BH = (H + 3) / 4;
    int fails = 0;

    for (unsigned ci = 0; ci < sizeof(cases) / sizeof(*cases); ci++) {
        VkImageCreateInfo src_ic = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = cases[ci].raw_fmt, .extent = { BW, BH, 1 }, .mipLevels = 1, .arrayLayers = 1,
            .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        };
        VkImage src_img;
        CK(vkCreateImage(dev, &src_ic, 0, &src_img));
        VkMemoryRequirements sr;
        vkGetImageMemoryRequirements(dev, src_img, &sr);
        VkMemoryAllocateInfo sai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = sr.size, .memoryTypeIndex = mtype(sr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VkDeviceMemory src_mem;
        CK(vkAllocateMemory(dev, &sai, 0, &src_mem));
        CK(vkBindImageMemory(dev, src_img, src_mem, 0));

        VkImageCreateInfo dst_ic = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = cases[ci].bc_fmt, .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1,
            .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        VkImage dst_img;
        CK(vkCreateImage(dev, &dst_ic, 0, &dst_img));
        VkMemoryRequirements dr;
        vkGetImageMemoryRequirements(dev, dst_img, &dr);
        VkMemoryAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = dr.size, .memoryTypeIndex = mtype(dr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VkDeviceMemory dst_mem;
        CK(vkAllocateMemory(dev, &dai, 0, &dst_mem));
        CK(vkBindImageMemory(dev, dst_img, dst_mem, 0));

        size_t raw_sz = (size_t)BW * BH * cases[ci].bb;
        size_t rb_sz = (size_t)W * H * 4;
        VkBuffer sb, rb;
        VkDeviceMemory sm, rm;
        uint8_t *sp, *rp;
        mkbuf(raw_sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &sb, &sm, (void **)&sp);
        mkbuf(rb_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rb, &rm, (void **)&rp);
        srand(777 + ci);
        for (size_t i = 0; i < raw_sz; i++) sp[i] = (uint8_t)rand();
        memset(rp, 0xCC, rb_sz);

        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CK(vkBeginCommandBuffer(cb, &bi));
        VkImageMemoryBarrier b[2] = {
            { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
              .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u, .image = src_img,
              .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } },
            { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
              .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u, .image = dst_img,
              .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } },
        };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 2, b);
        VkBufferImageCopy up = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { BW, BH, 1 } };
        vkCmdCopyBufferToImage(cb, sb, src_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);

        b[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b[0]);

        VkImageCopy icpy = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .extent = { BW, BH, 1 },
        };
        vkCmdCopyImage(cb, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &icpy);

        b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b[1]);

        VkBufferImageCopy dn = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };
        vkCmdCopyImageToBuffer(cb, dst_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &dn);
        CK(vkEndCommandBuffer(cb));

        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
        CK(vkQueueSubmit(queue, 1, &si, 0));
        CK(vkQueueWaitIdle(queue));

        size_t bad = 0, tot = 0;
        uint8_t t8[4 * 4 * 4];
        for (uint32_t by = 0; by < BH; by++) {
            for (uint32_t bx = 0; bx < BW; bx++) {
                const uint8_t *blk = sp + ((size_t)by * BW + bx) * cases[ci].bb;
                if (cases[ci].kind == 1) bcdec_bc1(blk, t8, 16);
                else bcdec_bc7(blk, t8, 16);
                for (uint32_t yy = 0; yy < 4; yy++) {
                    for (uint32_t xx = 0; xx < 4; xx++) {
                        uint32_t x = bx * 4 + xx, y = by * 4 + yy;
                        if (x >= W || y >= H) continue;
                        tot++;
                        if (memcmp(rp + ((size_t)y * W + x) * 4, t8 + (yy * 4 + xx) * 4, 4))
                            bad++;
                    }
                }
            }
        }
        printf("%-18s %zu/%zu texels mismatched -> %s\n", cases[ci].name, bad, tot, bad ? "FAIL" : "OK");
        if (bad) fails++;

        vkDestroyImage(dev, src_img, 0); vkFreeMemory(dev, src_mem, 0);
        vkDestroyImage(dev, dst_img, 0); vkFreeMemory(dev, dst_mem, 0);
        vkDestroyBuffer(dev, sb, 0); vkFreeMemory(dev, sm, 0);
        vkDestroyBuffer(dev, rb, 0); vkFreeMemory(dev, rm, 0);
    }

    vkFreeCommandBuffers(dev, pool, 1, &cb);
    vkDestroyCommandPool(dev, pool, 0);
    vkDestroyDevice(dev, 0);
    vkDestroyInstance(inst, 0);
    printf(fails ? "RESULT: %d FAIL\n" : "RESULT: ALL OK\n", fails);
    return fails;
}
