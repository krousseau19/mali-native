// membw: CPU<->GPU bandwidth per memory type + submit latency (mali-native)
// Build : gcc -O2 -o membw membw.c -lvulkan   (-I ~/src/Vulkan-Headers-1.4.304/include)
// Usage: mali-vk ./membw [size_MiB]
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#define CK(x) do { VkResult r_ = (x); if (r_) { fprintf(stderr, "%s -> %d\n", #x, r_); exit(1); } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static VkDevice dev; static VkPhysicalDevice pd; static VkQueue q; static uint32_t qf;
static VkPhysicalDeviceMemoryProperties mp; static VkCommandPool pool;

typedef struct { VkBuffer b; VkDeviceMemory m; void *p; uint32_t type; } Buf;

static Buf mkbuf(VkDeviceSize sz, uint32_t type) {
    Buf B = { .type = type };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    CK(vkCreateBuffer(dev, &bi, NULL, &B.b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, B.b, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type };
    CK(vkAllocateMemory(dev, &ai, NULL, &B.m));
    CK(vkBindBufferMemory(dev, B.b, B.m, 0));
    if (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        CK(vkMapMemory(dev, B.m, 0, VK_WHOLE_SIZE, 0, &B.p));
    return B;
}
static void freebuf(Buf *B) { vkDestroyBuffer(dev, B->b, NULL); vkFreeMemory(dev, B->m, NULL); }

static int coherent(uint32_t t) { return !!(mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT); }
static void inval(Buf *B) { if (!coherent(B->type)) { VkMappedMemoryRange r = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = B->m, .size = VK_WHOLE_SIZE }; vkInvalidateMappedMemoryRanges(dev, 1, &r); } }
static void flush(Buf *B) { if (!coherent(B->type)) { VkMappedMemoryRange r = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = B->m, .size = VK_WHOLE_SIZE }; vkFlushMappedMemoryRanges(dev, 1, &r); } }

static double gpu_copy(Buf *s, Buf *d, VkDeviceSize sz, int reps) {
    VkCommandBuffer cb; VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    CK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CK(vkBeginCommandBuffer(cb, &bi));
    VkBufferCopy c = { 0, 0, sz };
    for (int i = 0; i < reps; i++) vkCmdCopyBuffer(cb, s->b, d->b, 1, &c);
    CK(vkEndCommandBuffer(cb));
    VkFence f; VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fi, NULL, &f));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    CK(vkQueueSubmit(q, 1, &si, f)); CK(vkWaitForFences(dev, 1, &f, 1, UINT64_MAX)); CK(vkResetFences(dev, 1, &f)); // warmup
    double t = now();
    CK(vkQueueSubmit(q, 1, &si, f)); CK(vkWaitForFences(dev, 1, &f, 1, UINT64_MAX));
    t = now() - t;
    vkDestroyFence(dev, f, NULL); vkFreeCommandBuffers(dev, pool, 1, &cb);
    return (double)sz * reps / t / 1e9;
}

int main(int argc, char **argv) {
    VkDeviceSize sz = (argc > 1 ? atoi(argv[1]) : 64) << 20;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CK(vkCreateInstance(&ii, NULL, &inst));
    uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    printf("GPU %s, buffer %llu MiB\n", pp.deviceName, (unsigned long long)(sz >> 20));
    float pr = 1; VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &pr };
    qf = 0;
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
    CK(vkCreateDevice(pd, &di, NULL, &dev)); vkGetDeviceQueue(dev, qf, 0, &q);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    CK(vkCreateCommandPool(dev, &pci, NULL, &pool));

    char *sys = aligned_alloc(4096, sz), *sys2 = aligned_alloc(4096, sz);
    memset(sys, 1, sz); memset(sys2, 2, sz);
    double t;
    t = now(); for (int i = 0; i < 4; i++) memcpy(sys2, sys, sz); t = now() - t;
    printf("malloc->malloc memcpy          : %6.2f GB/s\n", 4.0 * sz / t / 1e9);

    for (uint32_t ty = 0; ty < mp.memoryTypeCount; ty++) {
        VkMemoryPropertyFlags fl = mp.memoryTypes[ty].propertyFlags;
        if (!(fl & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || (fl & VK_MEMORY_PROPERTY_PROTECTED_BIT)) continue;
        Buf B = mkbuf(sz, ty);
        printf("-- type %u (%s%s)\n", ty, coherent(ty) ? "COHERENT" : "", (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "CACHED" : "");
        t = now(); for (int i = 0; i < 4; i++) { memcpy(B.p, sys, sz); flush(&B); } t = now() - t;
        printf("   CPU write (memcpy to)       : %6.2f GB/s\n", 4.0 * sz / t / 1e9);
        t = now(); for (int i = 0; i < 4; i++) { inval(&B); memcpy(sys2, B.p, sz); } t = now() - t;
        printf("   CPU read  (memcpy from)     : %6.2f GB/s\n", 4.0 * sz / t / 1e9);
        t = now(); for (int i = 0; i < 4; i++) { flush(&B); } t = now() - t;
        if (!coherent(ty)) printf("   flush only                  : %6.2f ms\n", t / 4 * 1e3);
        freebuf(&B);
    }
    // GPU copies
    Buf dl = mkbuf(sz, 2 /*lazily?*/ ), h0, h1, dl2;
    freebuf(&dl);
    // device-local non-host-visible: none in this driver apart from LAZILY/PROTECTED -> use type 0 as "device"
    h0 = mkbuf(sz, 0); h1 = mkbuf(sz, 1); dl2 = mkbuf(sz, 0);
    printf("-- copies GPU (vkCmdCopyBuffer x8)\n");
    printf("   type0 -> type0              : %6.2f GB/s\n", gpu_copy(&h0, &dl2, sz, 8));
    printf("   type1 -> type0 (cached src) : %6.2f GB/s\n", gpu_copy(&h1, &h0, sz, 8));
    printf("   type0 -> type1 (cached dst) : %6.2f GB/s\n", gpu_copy(&h0, &h1, sz, 8));
    printf("   type1 -> type1              : %6.2f GB/s\n", gpu_copy(&h1, &h1, sz / 2, 8) );

    // latence soumission vide + attente fence
    VkFence f; VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; CK(vkCreateFence(dev, &fi, NULL, &f));
    VkCommandBuffer cb; VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(cb, &bi));
    VkBufferCopy c = { 0, 0, 256 }; vkCmdCopyBuffer(cb, h0.b, dl2.b, 1, &c); CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    double lat[200];
    for (int i = 0; i < 200; i++) {
        double a = now(); CK(vkQueueSubmit(q, 1, &si, f)); CK(vkWaitForFences(dev, 1, &f, 1, UINT64_MAX)); lat[i] = now() - a; vkResetFences(dev, 1, &f);
        if (i % 50 == 49) { struct timespec s = { 0, 20000000 }; nanosleep(&s, NULL); } // let the GPU idle now and then
    }
    double mn = 1, mx = 0, sum = 0; for (int i = 10; i < 200; i++) { if (lat[i] < mn) mn = lat[i]; if (lat[i] > mx) mx = lat[i]; sum += lat[i]; }
    printf("-- submit+fence round trip (small copy): min %.0f us, avg %.0f us, max %.0f us\n", mn * 1e6, sum / 190 * 1e6, mx * 1e6);
    vkDeviceWaitIdle(dev);
    return 0;
}
