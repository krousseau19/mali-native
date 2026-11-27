// GPU validation of VK_LAYER_mali_compat BCn -> ETC2/EAC transcoding.
// Synthetic image -> BCn (etcpak encoders) -> upload through the layer ->
// Mali samples it (texelFetch in a compute shader) -> compare with the bcdec
// reference decode of the BC data (what a Windows GPU would show). PSNR per format.
#include <vulkan/vulkan.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "ProcessDxtc.hpp"
#include "bc7enc.h"
#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#include "../bcdec.h"

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(2); } } while (0)
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b, VkMemoryPropertyFlags f) { for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((b >> i & 1) && (mp.memoryTypes[i].propertyFlags & f) == f) return i; return 0; }
static void mkbuf(VkDeviceSize sz, VkBufferUsageFlags u, VkBuffer *b, VkDeviceMemory *m, void **p) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = sz; bi.usage = u; CK(vkCreateBuffer(dev, &bi, 0, b));
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(dev, *b, &r);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = r.size; ai.memoryTypeIndex = mt(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CK(vkAllocateMemory(dev, &ai, 0, m)); CK(vkBindBufferMemory(dev, *b, *m, 0)); CK(vkMapMemory(dev, *m, 0, VK_WHOLE_SIZE, 0, p));
}

struct Fmt { VkFormat f; const char *name; int kind; int bb; int nch; int srgb; };

int main() {
    const uint32_t W = 1024, H = 512;
    // synthetic "texture": gradients + rings + soft edges + alpha ramp
    std::vector<uint32_t> img(W * H);
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        float fx = x / (float)W, fy = y / (float)H;
        float ring = 0.5f + 0.5f * sinf(sqrtf((fx - .5f) * (fx - .5f) + (fy - .5f) * (fy - .5f)) * 40.f);
        uint8_t r = (uint8_t)(255 * fx), g = (uint8_t)(255 * ring), b = (uint8_t)(255 * fy * (1 - fx));
        uint8_t a = (uint8_t)(255 * (0.5f + 0.5f * cosf(fx * 6.28f)));
        img[y * W + x] = r | (g << 8) | (b << 16) | ((uint32_t)a << 24);
    }
    bc7enc_compress_block_init();
    bc7enc_compress_block_params bp; bc7enc_compress_block_params_init(&bp);

    Fmt fmts[] = {
        {VK_FORMAT_BC1_RGB_UNORM_BLOCK, "BC1_RGB", 1, 8, 3, 0}, {VK_FORMAT_BC1_RGBA_SRGB_BLOCK, "BC1_RGBA_SRGB", 1, 8, 3, 1},
        {VK_FORMAT_BC3_UNORM_BLOCK, "BC3", 3, 16, 4, 0}, {VK_FORMAT_BC7_UNORM_BLOCK, "BC7", 7, 16, 4, 0},
        {VK_FORMAT_BC7_SRGB_BLOCK, "BC7_SRGB", 7, 16, 4, 1}, {VK_FORMAT_BC4_UNORM_BLOCK, "BC4", 4, 8, 1, 0},
        {VK_FORMAT_BC5_UNORM_BLOCK, "BC5", 5, 16, 2, 0},
    };

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance inst; CK(vkCreateInstance(&ici, 0, &inst));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd); vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float pr = 1; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; q.queueCount = 1; q.pQueuePriorities = &pr;
    VkPhysicalDeviceFeatures en{}; en.textureCompressionBC = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q; dci.pEnabledFeatures = &en;
    CK(vkCreateDevice(pd, &dci, 0, &dev)); VkQueue qu; vkGetDeviceQueue(dev, 0, 0, &qu);

    // compute pipeline
    FILE *f = fopen("fetch.spv", "rb"); fseek(f, 0, 2); long cs = ftell(f); rewind(f); std::vector<uint32_t> code(cs / 4); fread(code.data(), 1, cs, f); fclose(f);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize = cs; smi.pCode = code.data(); VkShaderModule sm; CK(vkCreateShaderModule(dev, &smi, 0, &sm));
    VkDescriptorSetLayoutBinding bd[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0}};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; dl.bindingCount = 2; dl.pBindings = bd; VkDescriptorSetLayout dsl; CK(vkCreateDescriptorSetLayout(dev, &dl, 0, &dsl));
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pli.setLayoutCount = 1; pli.pSetLayouts = &dsl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &pli, 0, &pl));
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO}; cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", 0}; cpi.layout = pl;
    VkPipeline pipe; CK(vkCreateComputePipelines(dev, 0, 1, &cpi, 0, &pipe));
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO}; VkSampler smp; CK(vkCreateSampler(dev, &sci, 0, &smp));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO}; dpi.maxSets = 16; dpi.poolSizeCount = 2; dpi.pPoolSizes = ps; VkDescriptorPool dp; CK(vkCreateDescriptorPool(dev, &dpi, 0, &dp));
    VkCommandPoolCreateInfo cpo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpo, 0, &pool));
    VkCommandBufferAllocateInfo cba{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cba.commandPool = pool; cba.commandBufferCount = 1; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cba, &cb));

    int fails = 0;
    for (auto &fm : fmts) {
        uint32_t bw = W / 4, bh = H / 4; size_t bcsz = (size_t)bw * bh * fm.bb;
        std::vector<uint64_t> bc(bcsz / 8);
        for (uint32_t by = 0; by < bh; by++) {
            const uint32_t *row = img.data() + (size_t)by * 4 * W; uint64_t *o = bc.data() + (size_t)by * bw * (fm.bb / 8);
            switch (fm.kind) { case 1: CompressBc1(row, o, bw, W); break; case 3: CompressBc3(row, o, bw, W); break;
                               case 4: CompressBc4(row, o, bw, W); break; case 5: CompressBc5(row, o, bw, W); break;
                               case 7: CompressBc7(row, o, bw, W, &bp); break; }
        }
        // reference decode (bcdec) -> RGBA8
        std::vector<uint8_t> ref((size_t)W * H * 4, 0);
        for (uint32_t by = 0; by < bh; by++) for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *blk = (const uint8_t *)bc.data() + ((size_t)by * bw + bx) * fm.bb; uint8_t t[64];
            switch (fm.kind) { case 1: bcdec_bc1(blk, t, 16); break; case 3: bcdec_bc3(blk, t, 16); break; case 7: bcdec_bc7(blk, t, 16); break;
                case 4: { uint8_t r[16]; bcdec_bc4(blk, r, 4, 0); for (int i = 0; i < 16; i++) { t[i*4] = r[i]; t[i*4+1] = t[i*4+2] = 0; t[i*4+3] = 255; } } break;
                case 5: { uint8_t r[32]; bcdec_bc5(blk, r, 8, 0); for (int i = 0; i < 16; i++) { t[i*4] = r[i*2]; t[i*4+1] = r[i*2+1]; t[i*4+2] = 0; t[i*4+3] = 255; } } break; }
            for (int yy = 0; yy < 4; yy++) memcpy(&ref[(((size_t)by * 4 + yy) * W + bx * 4) * 4], t + yy * 16, 16);
        }
        VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; ic.imageType = VK_IMAGE_TYPE_2D; ic.format = fm.f; ic.extent = {W, H, 1}; ic.mipLevels = 1; ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT; ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImage im; CK(vkCreateImage(dev, &ic, 0, &im));
        VkMemoryRequirements ir; vkGetImageMemoryRequirements(dev, im, &ir);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = ir.size; ai.memoryTypeIndex = mt(ir.memoryTypeBits, 0);
        VkDeviceMemory imm; CK(vkAllocateMemory(dev, &ai, 0, &imm)); CK(vkBindImageMemory(dev, im, imm, 0));
        VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vc.image = im; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = fm.f; vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView iv; CK(vkCreateImageView(dev, &vc, 0, &iv));
        VkBuffer sb, ob; VkDeviceMemory sbm, obm; void *sp, *op;
        mkbuf(bcsz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &sb, &sbm, &sp); memcpy(sp, bc.data(), bcsz);
        mkbuf((size_t)W * H * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &ob, &obm, &op);
        VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO}; dsa.descriptorPool = dp; dsa.descriptorSetCount = 1; dsa.pSetLayouts = &dsl; VkDescriptorSet ds; CK(vkAllocateDescriptorSets(dev, &dsa, &ds));
        VkDescriptorImageInfo dii{smp, iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; VkDescriptorBufferInfo dbi{ob, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii, 0, 0},
                                      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &dbi, 0}};
        vkUpdateDescriptorSets(dev, 2, wr, 0, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb, &bi));
        VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}; b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b1.image = im; b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b1);
        VkBufferImageCopy cs8[8];
        for (int k = 0; k < 8; k++) { VkBufferImageCopy &c = cs8[k]; c = {}; c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageOffset = {0, (int32_t)(k * H / 8), 0}; c.imageExtent = {W, H / 8, 1}; c.bufferOffset = (VkDeviceSize)k * (H / 8 / 4) * bw * fm.bb; }
        vkCmdCopyBufferToImage(cb, sb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 8, cs8);
        VkImageMemoryBarrier b2 = b1; b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, 0, 0, 0, 1, &b2);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, 0);
        uint32_t pcv[2] = {W, H}; vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pcv); vkCmdDispatch(cb, W / 8, H / 8, 1);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0, 0, 0);
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb; CK(vkQueueSubmit(qu, 1, &si, 0)); CK(vkQueueWaitIdle(qu));
        // compare (GPU returns linear for SRGB views: convert reference)
        const float *g = (const float *)op; double se = 0; long cnt = 0; double maxd = 0;
        for (uint32_t i = 0; i < W * H; i++) for (int ch = 0; ch < fm.nch; ch++) {
            double r = ref[i * 4 + ch] / 255.0;
            if (fm.srgb && ch < 3) r = r <= 0.04045 ? r / 12.92 : pow((r + 0.055) / 1.055, 2.4);
            double v = g[i * 4 + ch];
            if (fm.srgb && ch < 3) { // compare in sRGB space
                v = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055;
                r = ref[i * 4 + ch] / 255.0;
            }
            double d = (v - r) * 255.0; se += d * d; cnt++; if (fabs(d) > maxd) maxd = fabs(d);
        }
        { double cse[4]={0}; for (uint32_t i = 0; i < W * H; i++) for (int ch = 0; ch < 4; ch++) { double d=(g[i*4+ch]-ref[i*4+ch]/255.0)*255; cse[ch]+=d*d; }
          double sw[2]={0}; for (uint32_t i = 0; i < W * H; i++) { double d0=(g[i*4+0]-ref[i*4+2]/255.0)*255, d2=(g[i*4+2]-ref[i*4+0]/255.0)*255; sw[0]+=d0*d0; sw[1]+=d2*d2; }
          printf("   channel PSNR R=%.1f G=%.1f B=%.1f A=%.1f | if R<->B: R=%.1f B=%.1f\n", 10*log10(65025/(cse[0]/(W*H)+1e-9)),10*log10(65025/(cse[1]/(W*H)+1e-9)),10*log10(65025/(cse[2]/(W*H)+1e-9)),10*log10(65025/(cse[3]/(W*H)+1e-9)),10*log10(65025/(sw[0]/(W*H)+1e-9)),10*log10(65025/(sw[1]/(W*H)+1e-9))); }
        double mse = se / cnt, psnr = mse > 0 ? 10 * log10(255.0 * 255.0 / mse) : 99;
        int ok = psnr >= 30.0;
        printf("%-14s -> GPU: PSNR %.1f dB, ecart max %.0f/255  %s\n", fm.name, psnr, maxd, ok ? "OK" : "FAIL");
        if (!ok) fails++;
        vkDestroyImageView(dev, iv, 0); vkDestroyImage(dev, im, 0); vkFreeMemory(dev, imm, 0);
        vkDestroyBuffer(dev, sb, 0); vkFreeMemory(dev, sbm, 0); vkDestroyBuffer(dev, ob, 0); vkFreeMemory(dev, obm, 0);
    }
    printf(fails ? "RESULT: %d FAIL\n" : "RESULT: ALL OK\n", fails);
    return fails;
}
