/* freed_va_test [freed|trunc]
 *   freed (default): a shader reads, through its device address, a buffer whose memory was
 *     already freed -> TRANSLATION_FAULT; the fault report must say "FREED VkDeviceMemory".
 *   trunc: the buffer stays alive but the shader gets its address truncated to 32 bits
 *     -> fault at a low VA; the report must say "TRUNCATED? low 32 bits match LIVE".
 * Deliberate GPU fault: run only with tools/run-tests.sh --with-faults. */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
static void mkbuf(VkDeviceSize sz,VkBufferUsageFlags u,VkBuffer*b,VkDeviceMemory*m){
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=sz,.usage=u};CK(vkCreateBuffer(dev,&bi,0,b));
  VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,*b,&r);
  VkMemoryAllocateFlagsInfo fl={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
  VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.pNext=&fl,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,6)};
  CK(vkAllocateMemory(dev,&ai,0,m));CK(vkBindBufferMemory(dev,*b,*m,0));}
int main(int argc,char**argv){
  int trunc=argc>1&&argv[1][0]=='t';
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceVulkan12Features v12={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,.bufferDeviceAddress=1};
  VkPhysicalDeviceFeatures2 f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&v12,.features={.shaderInt64=1}};
  /* VK_EXT_device_fault is NOT enabled here: the layer enables it itself (MALI_COMPAT_FAULT_REPORT=1) */
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&f2,.queueCreateInfoCount=1,.pQueueCreateInfos=&q};
  CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  /* victim: 256 MiB buffer (own kbase region: libmali pools small allocations), address taken, then destroyed + freed */
  VkBuffer vb,db;VkDeviceMemory vm,dm;
  mkbuf(256u<<20,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,&vb,&vm);
  VkBufferDeviceAddressInfo bai={.sType=VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,.buffer=vb};VkDeviceAddress va=vkGetBufferDeviceAddress(dev,&bai);
  mkbuf(4096,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,&db,&dm);
  if(!trunc){vkDestroyBuffer(dev,vb,0);vkFreeMemory(dev,vm,0);}
  printf("victim va=0x%llx %s\n",(unsigned long long)va,trunc?"kept, address truncated to 32 bits":"freed");fflush(stdout);
  FILE*fp=fopen("read_va.comp.spv","rb");if(!fp){printf("FAIL no spv\n");return 2;}static uint32_t code[65536];size_t sz=fread(code,1,sizeof code,fp);fclose(fp);
  VkShaderModuleCreateInfo smi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=sz,.pCode=code};VkShaderModule sm;CK(vkCreateShaderModule(dev,&smi,0,&sm));
  VkDescriptorSetLayoutBinding bd={0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0};
  VkDescriptorSetLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=1,.pBindings=&bd};VkDescriptorSetLayout dsl;CK(vkCreateDescriptorSetLayout(dev,&lci,0,&dsl));
  VkPushConstantRange pcr={VK_SHADER_STAGE_COMPUTE_BIT,0,8};
  VkPipelineLayoutCreateInfo pli={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&dsl,.pushConstantRangeCount=1,.pPushConstantRanges=&pcr};VkPipelineLayout pl;CK(vkCreatePipelineLayout(dev,&pli,0,&pl));
  VkComputePipelineCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=sm,.pName="main"},.layout=pl};VkPipeline pp;CK(vkCreateComputePipelines(dev,0,1,&cpi,0,&pp));
  VkDescriptorPoolSize ps={VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1};VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=1,.pPoolSizes=&ps};VkDescriptorPool pool;CK(vkCreateDescriptorPool(dev,&dpi,0,&pool));
  VkDescriptorSetAllocateInfo dsa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&dsl};VkDescriptorSet ds;CK(vkAllocateDescriptorSets(dev,&dsa,&ds));
  VkDescriptorBufferInfo dbi={db,0,VK_WHOLE_SIZE};VkWriteDescriptorSet w={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&dbi};vkUpdateDescriptorSets(dev,1,&w,0,0);
  VkCommandPoolCreateInfo cpci={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};VkCommandPool cp;CK(vkCreateCommandPool(dev,&cpci,0,&cp));
  VkCommandBufferAllocateInfo cba={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=cp,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};VkCommandBuffer cb;CK(vkAllocateCommandBuffers(dev,&cba,&cb));
  VkCommandBufferBeginInfo bgi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(cb,&bgi));
  vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pp);vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,0);
  VkDeviceAddress a=va+0x1000; if(trunc) a&=0xffffffffull;vkCmdPushConstants(cb,pl,VK_SHADER_STAGE_COMPUTE_BIT,0,8,&a);vkCmdDispatch(cb,16,1,1);CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cb};CK(vkQueueSubmit(qu,1,&si,0));
  VkResult r=vkQueueWaitIdle(qu);
  printf("RESULT: vkQueueWaitIdle = %d (%s)\n",r,r==VK_ERROR_DEVICE_LOST?"DEVICE_LOST as expected":"no fault?");
  return 0;}
