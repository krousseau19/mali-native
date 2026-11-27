// cached_readback_test: does the CPU read correct data from a LINEAR image in non-coherent
// HOST_CACHED memory after GPU rendering, WITHOUT a barrier to HOST (like Zink/DXVK/vkd3d
// when presenting), with the same chaining as the WSI (app submit -> semaphore ->
// empty WSI submit -> fence), then vkInvalidateMappedMemoryRanges?
// The CPU reads the image BEFORE each render to fill its cache with the old value.
// Usage: mali-vk ./cached_readback_test [iterations]   -> exit code 0 if everything is correct
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do { VkResult r_ = (x); if (r_) { fprintf(stderr, "%s -> %d\n", #x, r_); exit(2); } } while (0)

int main(int argc, char **argv) {
    int iters = argc > 1 ? atoi(argv[1]) : 300;
    const uint32_t W = 1920, H = 1080;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CK(vkCreateInstance(&ii, NULL, &inst));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float pr = 1; VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    VkDevice dev; CK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img; CK(vkCreateImage(dev, &ici, NULL, &img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t ty = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((mr.memoryTypeBits & (1u << i)) && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { ty = i; break; }
    }
    if (ty == UINT32_MAX) { printf("no non-coherent CACHED memory type for the image\n"); return 2; }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = ty };
    VkDeviceMemory mem; CK(vkAllocateMemory(dev, &ai, NULL, &mem)); CK(vkBindImageMemory(dev, img, mem, 0));
    VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }; VkSubresourceLayout lay; vkGetImageSubresourceLayout(dev, img, &sr, &lay);
    volatile uint32_t *p; CK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p));

    VkImageView view; VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = ici.format, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    CK(vkCreateImageView(dev, &vci, NULL, &view));
    VkAttachmentDescription ad = { 0, ici.format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ar };
    VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sd };
    VkRenderPass rp; CK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
    VkFramebufferCreateInfo fbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &view, .width = W, .height = H, .layers = 1 };
    VkFramebuffer fb; CK(vkCreateFramebuffer(dev, &fbi, NULL, &fb));

    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool; CK(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBuffer cb; VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkSemaphore sem; VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }; CK(vkCreateSemaphore(dev, &sci, NULL, &sem));
    VkFence fence; VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fci, NULL, &fence));

    VkMappedMemoryRange rng = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = mem, .size = VK_WHOLE_SIZE };
    int bad_frames = 0;
    for (int it = 0; it < iters; it++) {
        uint32_t color = 0xff000000u | (uint32_t)(it * 2654435761u >> 8);
        // the CPU reads the whole image -> cache lines filled with the old value
        volatile uint32_t sink = 0;
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x += 16) sink += p[(lay.offset + y * lay.rowPitch) / 4 + x];
        (void)sink;

        CK(vkResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CK(vkBeginCommandBuffer(cb, &bi));
        VkClearValue cv = { .color.float32 = { ((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, 1.f } };
        VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb,
            .renderArea = { { 0, 0 }, { W, H } }, .clearValueCount = 1, .pClearValues = &cv };
        vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(cb);            // no barrier to HOST: like an app that presents
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo s1 = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &sem };
        CK(vkQueueSubmit(q, 1, &s1, VK_NULL_HANDLE));
        VkPipelineStageFlags st = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;   // like the WSI's sync_queue_submit
        VkSubmitInfo s2 = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &sem, .pWaitDstStageMask = &st };
        CK(vkQueueSubmit(q, 1, &s2, fence));
        CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX)); CK(vkResetFences(dev, 1, &fence));
        if (!getenv("CRT_NO_INVALIDATE")) CK(vkInvalidateMappedMemoryRanges(dev, 1, &rng));   // CRT_NO_INVALIDATE=1 : controle negatif

        uint32_t expect = 0; int wrong = 0; uint32_t first_bad = 0;
        // real value written by the GPU = pixel (0,0) read back after a full test; compare everything to it and to the expected color (rounding possible)
        expect = p[lay.offset / 4];
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
            uint32_t v = p[(lay.offset + y * lay.rowPitch) / 4 + x];
            if (v != expect) { if (!wrong) first_bad = y * W + x; wrong++; }
        }
        int dr = (int)((expect >> 16) & 255) - (int)((color >> 16) & 255), dg = (int)((expect >> 8) & 255) - (int)((color >> 8) & 255), db = (int)(expect & 255) - (int)(color & 255);
        int color_ok = abs(dr) <= 1 && abs(dg) <= 1 && abs(db) <= 1;
        if (wrong || !color_ok) {
            bad_frames++;
            if (bad_frames <= 5) printf("iteration %d: %d pixels differ (first %u), pixel0=%08x expected~%08x\n", it, wrong, first_bad, expect, color);
        }
    }
    printf("memory type %u, %d iterations, %d wrong frames -> %s\n", ty, iters, bad_frames, bad_frames ? "FAIL" : "OK");
    vkDeviceWaitIdle(dev);
    return bad_frames ? 1 : 0;
}
