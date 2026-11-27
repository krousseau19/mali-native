/* uaf_test MODE: destroy an object right after submitting work that still uses it
 * (what D3D12 games do via vkd3d-proton; harmless on desktop kernels, fatal on Mali CSF).
 *   mem   : vkDestroyBuffer + vkFreeMemory of the source buffer, then reuse the memory
 *   pipe  : vkDestroyPipeline (shader code)
 *   dpool : vkDestroyDescriptorPool (descriptor memory), then allocate+fill a new pool
 * Expected with MALI_COMPAT_DEFER_DESTROY=1: "RESULT: OK (no fault)". */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
static void mkbuf(VkDeviceSize sz,VkBuffer*b,VkDeviceMemory*m,uint32_t**p){VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=sz,.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};CK(vkCreateBuffer(dev,&bi,0,b));VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,*b,&r);VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,6)};CK(vkAllocateMemory(dev,&ai,0,m));CK(vkBindBufferMemory(dev,*b,*m,0));CK(vkMapMemory(dev,*m,0,VK_WHOLE_SIZE,0,(void**)p));}
int main(int argc,char**argv){
  const char*MODE=argc>1?argv[1]:"mem"; const uint32_t N=4u<<20; /* 16 MiB of uint */
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceVulkan12Features v12={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,.timelineSemaphore=1};
  VkPhysicalDeviceVulkan13Features v13={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,.pNext=&v12,.synchronization2=1};
  VkPhysicalDeviceFeatures2 f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&v13,.features={.robustBufferAccess=1}};
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&f2,.queueCreateInfoCount=1,.pQueueCreateInfos=&q};CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  VkBuffer sb,db;VkDeviceMemory sm,dm;uint32_t*sp,*dp;mkbuf((VkDeviceSize)N*4,&sb,&sm,&sp);mkbuf(4096,&db,&dm,&dp);for(uint32_t i=0;i<N;i++)sp[i]=1;
  VkDescriptorSetLayoutBinding bd[2]={{0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0},{1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0}};
  VkDescriptorSetLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=2,.pBindings=bd};VkDescriptorSetLayout dsl;CK(vkCreateDescriptorSetLayout(dev,&lci,0,&dsl));
  VkPushConstantRange pcr={VK_SHADER_STAGE_COMPUTE_BIT,0,8};VkPipelineLayoutCreateInfo pli={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&dsl,.pushConstantRangeCount=1,.pPushConstantRanges=&pcr};VkPipelineLayout pl;CK(vkCreatePipelineLayout(dev,&pli,0,&pl));
  VkDescriptorPoolSize ps={VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,2048};VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1024,.poolSizeCount=1,.pPoolSizes=&ps};VkDescriptorPool pool;CK(vkCreateDescriptorPool(dev,&dpi,0,&pool));
  VkDescriptorSetAllocateInfo dsa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&dsl};VkDescriptorSet ds;CK(vkAllocateDescriptorSets(dev,&dsa,&ds));
  VkDescriptorBufferInfo bi2[2]={{sb,0,VK_WHOLE_SIZE},{db,0,VK_WHOLE_SIZE}};VkWriteDescriptorSet w={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.descriptorCount=2,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=bi2};vkUpdateDescriptorSets(dev,1,&w,0,0);
  FILE*f=fopen("long.comp.spv","rb");if(!f){printf("FAIL no long.comp.spv\n");return 2;}fseek(f,0,2);long cs=ftell(f);rewind(f);void*code=malloc(cs);fread(code,1,cs,f);fclose(f);
  VkShaderModuleCreateInfo smi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=cs,.pCode=code};VkShaderModule shm;CK(vkCreateShaderModule(dev,&smi,0,&shm));
  VkComputePipelineCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=shm,.pName="main"},.layout=pl};VkPipeline pipe;CK(vkCreateComputePipelines(dev,0,1,&cpi,0,&pipe));
  VkCommandPoolCreateInfo cpo={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};VkCommandPool cp;CK(vkCreateCommandPool(dev,&cpo,0,&cp));VkCommandBufferAllocateInfo cba={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=cp,.commandBufferCount=1};VkCommandBuffer cb;CK(vkAllocateCommandBuffers(dev,&cba,&cb));
  VkCommandBufferBeginInfo bb={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(cb,&bb));vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipe);vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,0);
  uint32_t pcv[2]={N,3000};vkCmdPushConstants(cb,pl,VK_SHADER_STAGE_COMPUTE_BIT,0,8,pcv);
  for(int k=0;k<8;k++) vkCmdDispatch(cb,4096,1,1);
  CK(vkEndCommandBuffer(cb));
  VkCommandBufferSubmitInfo cbi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,.commandBuffer=cb};VkSubmitInfo2 si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,.commandBufferInfoCount=1,.pCommandBufferInfos=&cbi};
  CK(vkQueueSubmit2(qu,1,&si,0));
  /* --- the "too early" release --- */
  VkDeviceMemory junk[48]={0};VkBuffer jb[48]={0};
  if(!strcmp(MODE,"mem")){vkDestroyBuffer(dev,sb,0);vkFreeMemory(dev,sm,0);
    for(int i=0;i<48;i++){uint32_t*p;mkbuf((VkDeviceSize)N*4,&jb[i],&junk[i],&p);memset(p,0xA5,(size_t)N*4);}}
  else if(!strcmp(MODE,"pipe")){vkDestroyPipeline(dev,pipe,0);
    for(int i=0;i<64;i++){VkPipeline p2;CK(vkCreateComputePipelines(dev,0,1,&cpi,0,&p2));}}
  else if(!strcmp(MODE,"dpool")){vkDestroyDescriptorPool(dev,pool,0);
    for(int i=0;i<64;i++){VkDescriptorPool p2;CK(vkCreateDescriptorPool(dev,&dpi,0,&p2));VkDescriptorSetAllocateInfo a2=dsa;a2.descriptorPool=p2;VkDescriptorSet s2[64];VkDescriptorSetLayout ls[64];for(int j=0;j<64;j++)ls[j]=dsl;a2.descriptorSetCount=64;a2.pSetLayouts=ls;CK(vkAllocateDescriptorSets(dev,&a2,s2));
      VkDescriptorBufferInfo jbi[2]={{db,0,VK_WHOLE_SIZE},{db,0,VK_WHOLE_SIZE}};for(int j=0;j<64;j++){VkWriteDescriptorSet w2=w;w2.dstSet=s2[j];w2.pBufferInfo=jbi;vkUpdateDescriptorSets(dev,1,&w2,0,0);}}}
  else {printf("unknown mode\n");return 2;}
  VkResult rr=vkQueueWaitIdle(qu);
  if(rr){printf("RESULT: DEVICE_LOST (%d) mode %s\n",rr,MODE);return 1;}
  printf("RESULT: OK (no fault) mode %s acc=%u\n",MODE,dp[0]);return 0;}
