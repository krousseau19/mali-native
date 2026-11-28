/* oob_texel_test <oob index hex> [read|write|both]
 * Texel-buffer access far out of range with core robustBufferAccess enabled, as
 * vkd3d-proton does when it believes robustBufferAccess2 is supported (faked by the
 * compat layer). Prints RESULT OK / DEVICE_LOST. */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
static void mkbuf(VkDeviceSize sz,VkBufferUsageFlags u,VkBuffer*b,VkDeviceMemory*m,uint32_t**p){
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=sz,.usage=u};CK(vkCreateBuffer(dev,&bi,0,b));
  VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,*b,&r);
  VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,6)};
  CK(vkAllocateMemory(dev,&ai,0,m));CK(vkBindBufferMemory(dev,*b,*m,0));CK(vkMapMemory(dev,*m,0,VK_WHOLE_SIZE,0,(void**)p));}
int main(int argc,char**argv){
  uint32_t oob=argc>1?(uint32_t)strtoul(argv[1],0,16):0x3FFFFFFCu;
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  VkPhysicalDeviceProperties pp;vkGetPhysicalDeviceProperties(pd,&pp);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceFeatures f={.robustBufferAccess=1};
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&q,.pEnabledFeatures=&f};
  CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  const uint32_t N=1024, COUNT=100;   /* 100 valid elements, 64*16=1024 threads -> 924 out of range */
  VkBuffer sb,db;VkDeviceMemory sm,dm;uint32_t*sp,*dp;
  mkbuf(N*4,VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT,&sb,&sm,&sp);mkbuf(N*4,VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,&db,&dm,&dp);
  for(uint32_t i=0;i<N;i++){sp[i]=i*10;dp[i]=0xdeadbeef;}
  VkBufferViewCreateInfo vi={.sType=VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,.buffer=sb,.format=VK_FORMAT_R32_UINT,.offset=0,.range=COUNT*4};
  VkBufferView sv,dv;CK(vkCreateBufferView(dev,&vi,0,&sv));vi.buffer=db;CK(vkCreateBufferView(dev,&vi,0,&dv));
  FILE*fp=fopen("oob_texel.comp.spv","rb");if(!fp){printf("FAIL no spv\n");return 2;}static uint32_t code[65536];size_t sz=fread(code,1,sizeof code,fp);fclose(fp);
  VkShaderModuleCreateInfo smi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=sz,.pCode=code};VkShaderModule shm;CK(vkCreateShaderModule(dev,&smi,0,&shm));
  VkDescriptorSetLayoutBinding bd[2]={{0,VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0},{1,VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0}};
  VkDescriptorSetLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=2,.pBindings=bd};VkDescriptorSetLayout dsl;CK(vkCreateDescriptorSetLayout(dev,&lci,0,&dsl));
  VkPushConstantRange pcr={VK_SHADER_STAGE_COMPUTE_BIT,0,8};
  VkPipelineLayoutCreateInfo pli={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&dsl,.pushConstantRangeCount=1,.pPushConstantRanges=&pcr};VkPipelineLayout pl;CK(vkCreatePipelineLayout(dev,&pli,0,&pl));
  VkComputePipelineCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=shm,.pName="main"},.layout=pl};VkPipeline pip;CK(vkCreateComputePipelines(dev,0,1,&cpi,0,&pip));
  VkDescriptorPoolSize ps[2]={{VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,1},{VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,1}};
  VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=2,.pPoolSizes=ps};VkDescriptorPool pool;CK(vkCreateDescriptorPool(dev,&dpi,0,&pool));
  VkDescriptorSetAllocateInfo dsa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&dsl};VkDescriptorSet ds;CK(vkAllocateDescriptorSets(dev,&dsa,&ds));
  VkWriteDescriptorSet w[2]={{.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.dstBinding=0,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,.pTexelBufferView=&sv},
                             {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.dstBinding=1,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,.pTexelBufferView=&dv}};
  vkUpdateDescriptorSets(dev,2,w,0,0);
  VkCommandPoolCreateInfo cpci={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};VkCommandPool cp;CK(vkCreateCommandPool(dev,&cpci,0,&cp));
  VkCommandBufferAllocateInfo cba={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=cp,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};VkCommandBuffer cb;CK(vkAllocateCommandBuffers(dev,&cba,&cb));
  VkCommandBufferBeginInfo bgi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(cb,&bgi));
  vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pip);vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,1,&ds,0,0);
  uint32_t pcv[2]={COUNT,oob};vkCmdPushConstants(cb,pl,VK_SHADER_STAGE_COMPUTE_BIT,0,8,pcv);vkCmdDispatch(cb,N/64,1,1);CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cb};CK(vkQueueSubmit(qu,1,&si,0));
  VkResult r=vkQueueWaitIdle(qu);
  if(r){printf("RESULT: DEVICE_LOST (%d) with out-of-range index 0x%x (maxTexelBufferElements %u)\n",r,oob,pp.limits.maxTexelBufferElements);return 1;}
  int bad=0;for(uint32_t i=0;i<COUNT;i++)if(dp[i]!=i*10+1)bad++;
  printf("RESULT: OK no fault, index 0x%x, %d/%u in-range results wrong, dst[100]=0x%x (must stay 0xdeadbeef)\n",oob,bad,COUNT,dp[COUNT]);
  return 0;}
