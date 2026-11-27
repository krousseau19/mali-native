// gpushim: replaces lm_studio::system::SurveyGpus() (built without Vulkan in
// LM Studio's ARM64 runtime) with a real Vulkan device enumeration, so the UI
// shows the GPU and offers GPU offload.
// Structure layout taken from the disassembly of liblmstudiocore.so
// (runtime llama.cpp-linux-arm64 2.82.0).
#include <string>
#include <vector>
#include <unordered_map>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <vulkan/vulkan.h>

namespace lm_studio { namespace system {
enum class StatusCode : int { Unset = 0, Success = 1, Error = 2, NoDevicesFound = 3 };
enum class GpuIntegrationType : int { Unknown = 0, Integrated = 1, Discrete = 2 };
enum class GpuDetectionPlatform : int { Unknown = 0, ROCm = 1, CUDA = 2, OpenCl = 3, Metal = 4, DirectML = 5, Vulkan = 6 };
struct Result { StatusCode code; std::string message; };
struct GpuInfo {
    std::string name;                                   // 0
    int deviceId;                                       // 32
    unsigned long totalMemoryCapacityBytes;             // 40
    unsigned long dedicatedMemoryCapacityBytes;         // 48
    GpuIntegrationType integrationType;                 // 56
    GpuDetectionPlatform detectionPlatform;             // 60
    std::string detectionPlatformVersion;               // 64
    std::unordered_map<std::string, std::string> otherInfo; // 96
};
static_assert(sizeof(std::string) == 32, "abi");
static_assert(offsetof(GpuInfo, detectionPlatformVersion) == 64, "layout");
static_assert(offsetof(GpuInfo, otherInfo) == 96, "layout");

__attribute__((visibility("default")))
std::pair<Result, std::vector<GpuInfo>> SurveyGpus() {
    std::vector<GpuInfo> gpus;
    auto fail = [&](const char *m) {
        fprintf(stderr, "gpushim: %s\n", m);
        return std::make_pair(Result{StatusCode::NoDevicesFound, m}, gpus);
    };
    if (getenv("LMS_GPUSHIM_DISABLE")) return fail("disabled (LMS_GPUSHIM_DISABLE)");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return fail("libvulkan.so.1 not found");
    auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    auto create = (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName = "lms-gpushim"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ci.pApplicationInfo = &app;
    VkInstance inst;
    if (!create || create(&ci, nullptr, &inst) != VK_SUCCESS) return fail("vkCreateInstance a echoue");
    auto enumd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    auto props = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    auto mprops = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    auto destroy = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    uint32_t n = 0; enumd(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n); if (n) enumd(inst, &n, devs.data());
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p; props(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
        VkPhysicalDeviceMemoryProperties mp; mprops(devs[i], &mp);
        unsigned long heap = 0;
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
            if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[h].size > heap) heap = mp.memoryHeaps[h].size;
        if (const char *cap = getenv("LMS_GPUSHIM_VRAM_MB")) heap = strtoul(cap, nullptr, 10) << 20;
        GpuInfo g;
        g.name = p.deviceName;
        g.deviceId = (int)gpus.size();
        g.totalMemoryCapacityBytes = heap;
        g.dedicatedMemoryCapacityBytes = heap;
        g.integrationType = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? GpuIntegrationType::Discrete : GpuIntegrationType::Integrated;
        g.detectionPlatform = GpuDetectionPlatform::Vulkan;
        char v[32]; snprintf(v, sizeof v, "%u.%u.%u", VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion));
        g.detectionPlatformVersion = v;
        gpus.push_back(std::move(g));
    }
    destroy(inst, nullptr);
    if (gpus.empty()) return fail("no Vulkan GPU");
    fprintf(stderr, "gpushim: %zu GPU Vulkan : %s\n", gpus.size(), gpus[0].name.c_str());
    return {Result{StatusCode::Success, ""}, gpus};
}
}}
