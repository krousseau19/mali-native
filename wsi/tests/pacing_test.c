/* Frame pacing through the X11 SHM path (what Steam games use under Xwayland).
 * Simulates a game whose frames take a varying time: CPU "work" of MIN..MAX ms per frame
 * (uniform, deterministic), then clear + present (FIFO). Prints the FPS obtained and how many
 * frame intervals were >= 25 ms (a missed vblank at 60 Hz).
 *   pacing_test [frames=300] [min_ms=10] [max_ms=20] [present mode: fifo|mailbox]
 * Measured 2026-11-29: 12-18 ms -> 60 FPS, 14-21 ms -> 56.8 FPS, 8-24 ms -> 60 FPS. The
 * swapchain's presentation thread already queues frames (vkQueuePresent does not wait for the
 * previous X11 Present), so a deeper queue in the SHM presenter changed nothing; only frames
 * longer than 16.7 ms on average lose vblanks. Needs DISPLAY (Xwayland), WSI_NO_WAYLAND_BYPASS=1. */
#include <xcb/xcb.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xcb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CK(x) do { VkResult r_ = (x); if (r_ < 0) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(2); } } while (0)

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void busy_until(double t) { while (now_ms() < t) { } }

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 300;
    double mn = argc > 2 ? atof(argv[2]) : 10, mx = argc > 3 ? atof(argv[3]) : 20;
    VkPresentModeKHR mode = (argc > 4 && !strcmp(argv[4], "mailbox")) ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    /* "resize": window created 64x64 (like Wine's fullscreen windows), swapchain made at that
     * size, window enlarged to 640x360 after 30 frames: vkQueuePresentKHR must then return
     * VK_SUBOPTIMAL_KHR (so the app recreates its swapchain). */
    int resize = argc > 4 && !strcmp(argv[4], "resize");
    /* "tiny": 640x360 window but a 1x1 swapchain (what Skyrim got under Wine at 1280x800
     * fullscreen): SUBOPTIMAL expected from the first presents. Otherwise (fifo/mailbox) the
     * swapchain matches the window and SUBOPTIMAL must never be returned. */
    int tiny = argc > 4 && !strcmp(argv[4], "tiny");
    if (tiny) resize = 1;
    const uint32_t W = (resize && !tiny) ? 64 : 640, H = (resize && !tiny) ? 64 : 360;
    const uint32_t SW = tiny ? 1 : W, SH = tiny ? 1 : H;

    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) { printf("FAIL no X display\n"); return 2; }
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t win = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root, 0, 0, W, H, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual, 0, NULL);
    xcb_map_window(c, win);
    xcb_flush(c);

    const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = iext };
    VkInstance in; CK(vkCreateInstance(&ii, NULL, &in));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(in, &n, &pd);
    VkXcbSurfaceCreateInfoKHR si = { VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, .connection = c, .window = win };
    VkSurfaceKHR surf; CK(vkCreateXcbSurfaceKHR(in, &si, NULL, &surf));
    float pr = 1;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext };
    VkDevice dev; CK(vkCreateDevice(pd, &di, NULL, &dev));
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

    VkSurfaceCapabilitiesKHR caps; CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps));
    uint32_t nimg = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && nimg > caps.maxImageCount) nimg = caps.maxImageCount;
    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf, .minImageCount = nimg,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = { SW, SH },
        .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE };
    VkSwapchainKHR sc; CK(vkCreateSwapchainKHR(dev, &sci, NULL, &sc));
    CK(vkGetSwapchainImagesKHR(dev, sc, &nimg, NULL));
    VkImage imgs[8]; if (nimg > 8) nimg = 8; CK(vkGetSwapchainImagesKHR(dev, sc, &nimg, imgs));

    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandPool pool; CK(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBuffer cb[8];
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = nimg };
    CK(vkAllocateCommandBuffers(dev, &cai, cb));
    VkFence fence[8]; VkSemaphore acq[8], done[8];
    for (uint32_t i = 0; i < nimg; i++) {
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
        CK(vkCreateFence(dev, &fci, NULL, &fence[i]));
        VkSemaphoreCreateInfo sei = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        CK(vkCreateSemaphore(dev, &sei, NULL, &acq[i])); CK(vkCreateSemaphore(dev, &sei, NULL, &done[i]));
    }

    uint32_t rng = 12345;
    int late = 0, warm = 30, resized_at = -1, subopt_at = -1;
    double t_start = 0, t_prev = 0, worst = 0;
    for (int f = 0; f < frames + warm; f++) {
        uint32_t s = f % nimg;
        rng = rng * 1664525u + 1013904223u;
        double work = mn + (mx - mn) * ((rng >> 8) / 16777216.0);
        busy_until(now_ms() + work);                       /* the "game" computes its frame */
        CK(vkWaitForFences(dev, 1, &fence[s], VK_TRUE, UINT64_MAX)); CK(vkResetFences(dev, 1, &fence[s]));
        uint32_t idx; CK(vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq[s], VK_NULL_HANDLE, &idx));
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CK(vkBeginCommandBuffer(cb[s], &bi));
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = imgs[idx],
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        vkCmdPipelineBarrier(cb[s], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        VkClearColorValue col = { .float32 = { (f % 60) / 60.0f, 0.3f, 0.6f, 1 } };
        vkCmdClearColorImage(cb[s], imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cb[s], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        CK(vkEndCommandBuffer(cb[s]));
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo sub = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq[s], .pWaitDstStageMask = &ws,
            .commandBufferCount = 1, .pCommandBuffers = &cb[s], .signalSemaphoreCount = 1, .pSignalSemaphores = &done[s] };
        CK(vkQueueSubmit(q, 1, &sub, fence[s]));
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done[s],
            .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx };
        VkResult pr_ = vkQueuePresentKHR(q, &pi);
        CK(pr_);
        if (resize && !tiny && f == warm) {
            uint32_t v[2] = { 640, 360 };
            xcb_configure_window(c, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
            xcb_flush(c);
            resized_at = f;
        }
        if (pr_ == VK_SUBOPTIMAL_KHR && subopt_at < 0) subopt_at = f;
        if (tiny && f == 0) resized_at = -1;
        double t = now_ms();
        if (f == warm) t_start = t;
        if (f > warm) { double d = t - t_prev; if (d >= 25) late++; if (d > worst) worst = d; }
        t_prev = t;
    }
    double secs = (t_prev - t_start) / 1e3;
    if (resize) {
        if (subopt_at >= 0 && subopt_at > resized_at)
            printf("RESULT: resize OK, VK_SUBOPTIMAL_KHR %d frames after the resize\n", subopt_at - resized_at);
        else
            printf("RESULT: resize FAIL (suboptimal at %d, resized at %d)\n", subopt_at, resized_at);
        vkDeviceWaitIdle(dev);
        return subopt_at > resized_at ? 0 : 1;
    }
    if (subopt_at >= 0) { printf("RESULT: FAIL unexpected VK_SUBOPTIMAL_KHR at frame %d\n", subopt_at); return 1; }
    printf("RESULT: %d frames in %.2f s = %.1f FPS, %d intervals >= 25 ms, worst %.1f ms (work %.0f-%.0f ms, %s)\n",
           frames, secs, frames / secs, late, worst, mn, mx, mode == VK_PRESENT_MODE_FIFO_KHR ? "fifo" : "mailbox");
    vkDeviceWaitIdle(dev);
    return 0;
}
