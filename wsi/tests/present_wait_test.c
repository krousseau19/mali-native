/* Verify VK_KHR_present_id + VK_KHR_present_wait on the X11 SHM swapchain path.
 * Checks feature query, VK_TIMEOUT on an unpresented future ID, and VK_SUCCESS
 * once each presented frame completes on the WSI presentation thread. */
#include <xcb/xcb.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_xcb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CK(x) do { VkResult r_ = (x); if (r_ < 0) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(2); } } while (0)

int main(void)
{
    const uint32_t W = 256, H = 256;
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) { printf("FAIL no X display\n"); return 2; }
    xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t win = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, win, scr->root, 0, 0, W, H, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual, 0, NULL);
    xcb_map_window(c, win);
    xcb_flush(c);

    const char *iext[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_XCB_SURFACE_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
        "VK_KHR_surface_maintenance1",
    };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledExtensionCount = 4, .ppEnabledExtensionNames = iext };
    VkInstance in; CK(vkCreateInstance(&ii, NULL, &in));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(in, &n, &pd);

    VkPhysicalDevicePresentWaitFeaturesKHR pwf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR };
    VkPhysicalDevicePresentIdFeaturesKHR pif = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &pwf };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pif };
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!pif.presentId || !pwf.presentWait) {
        printf("FAIL features presentId=%u presentWait=%u\n", pif.presentId, pwf.presentWait);
        return 2;
    }

    VkXcbSurfaceCreateInfoKHR si = { VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, .connection = c, .window = win };
    VkSurfaceKHR surf; CK(vkCreateXcbSurfaceKHR(in, &si, NULL, &surf));

    float pr = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
    const char *dext[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_PRESENT_ID_EXTENSION_NAME,
        VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
        "VK_KHR_swapchain_maintenance1",
    };
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT en_m1 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT, .swapchainMaintenance1 = VK_TRUE
    };
    VkPhysicalDevicePresentWaitFeaturesKHR en_pw = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .pNext = &en_m1, .presentWait = VK_TRUE
    };
    VkPhysicalDevicePresentIdFeaturesKHR en_pi = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &en_pw, .presentId = VK_TRUE
    };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &en_pi, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qi, .enabledExtensionCount = 4, .ppEnabledExtensionNames = dext };
    VkDevice dev; CK(vkCreateDevice(pd, &di, NULL, &dev));
    PFN_vkWaitForPresentKHR pfnWait = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR");
    if (!pfnWait) { printf("FAIL vkWaitForPresentKHR missing\n"); return 2; }
    PFN_vkReleaseSwapchainImagesEXT pfnRel = (PFN_vkReleaseSwapchainImagesEXT)vkGetDeviceProcAddr(dev, "vkReleaseSwapchainImagesKHR");
    if (!pfnRel) { printf("FAIL vkReleaseSwapchainImagesKHR missing\n"); return 2; }
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

    VkSurfaceCapabilitiesKHR caps; CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps));
    uint32_t nimg = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && nimg > caps.maxImageCount) nimg = caps.maxImageCount;
    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf, .minImageCount = nimg,
        .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        .imageExtent = { W, H }, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE };
    VkSwapchainKHR sc; CK(vkCreateSwapchainKHR(dev, &sci, NULL, &sc));

    /* Waiting on an unsubmitted presentId with timeout=0 must return VK_TIMEOUT. */
    VkResult tr = pfnWait(dev, sc, 1, 0);
    if (tr != VK_TIMEOUT) { printf("FAIL expected VK_TIMEOUT for id=1 before present, got %d\n", tr); return 2; }

    VkSemaphore acq;
    VkSemaphoreCreateInfo sei = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    CK(vkCreateSemaphore(dev, &sei, NULL, &acq));

    for (uint64_t id = 1; id <= 10; id++) {
        uint32_t idx = 0;
        CK(vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq, VK_NULL_HANDLE, &idx));
        VkPresentIdKHR pid = { VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id };
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = &pid,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &acq,
            .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx };
        CK(vkQueuePresentKHR(q, &pi));
        VkResult wr = pfnWait(dev, sc, id, 2000000000ULL);
        if (wr != VK_SUCCESS) { printf("FAIL wait id=%llu returned %d\n", (unsigned long long)id, wr); return 2; }
    }

    /* Past IDs must return VK_SUCCESS immediately even with timeout=0. */
    if (pfnWait(dev, sc, 5, 0) != VK_SUCCESS) { printf("FAIL past id=5 did not return VK_SUCCESS\n"); return 2; }
    if (pfnWait(dev, sc, 99, 0) != VK_TIMEOUT) { printf("FAIL future id=99 did not return VK_TIMEOUT\n"); return 2; }

    vkDeviceWaitIdle(dev);
    vkDestroySemaphore(dev, acq, NULL);
    vkDestroySwapchainKHR(dev, sc, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroySurfaceKHR(in, surf, NULL);
    vkDestroyInstance(in, NULL);
    xcb_destroy_window(c, win);
    xcb_disconnect(c);
    printf("present_wait: 10/10 presents waited -> OK\n");
    return 0;
}
