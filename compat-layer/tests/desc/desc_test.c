#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
int main(int argc,char**argv){
  uint32_t WHICH=atoi(argv[1]); const uint32_t N=100000;
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  VkPhysicalDeviceVulkan12Features avail_v12={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceFeatures2 avail_f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&avail_v12};
  vkGetPhysicalDeviceFeatures2(pd,&avail_f2);
  if(!(avail_v12.descriptorIndexing&&avail_v12.runtimeDescriptorArray&&avail_v12.descriptorBindingPartiallyBound&&avail_v12.descriptorBindingVariableDescriptorCount&&avail_v12.shaderStorageBufferArrayNonUniformIndexing&&avail_v12.shaderSampledImageArrayNonUniformIndexing&&avail_v12.descriptorBindingStorageBufferUpdateAfterBind&&avail_v12.descriptorBindingSampledImageUpdateAfterBind)){printf("SKIP: GPU lacks Vulkan 1.2 descriptorIndexing features\n");return 77;}
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceVulkan12Features v12={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,.descriptorIndexing=1,.runtimeDescriptorArray=1,.descriptorBindingPartiallyBound=1,.descriptorBindingVariableDescriptorCount=1,.shaderStorageBufferArrayNonUniformIndexing=1,.shaderSampledImageArrayNonUniformIndexing=1,.descriptorBindingStorageBufferUpdateAfterBind=1,.descriptorBindingSampledImageUpdateAfterBind=1};
  VkPhysicalDeviceFeatures2 f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&v12};
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&f2,.queueCreateInfoCount=1,.pQueueCreateInfos=&q};CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=64,.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};VkBuffer ob;CK(vkCreateBuffer(dev,&bi,0,&ob));VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,ob,&r);
  VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,6)};VkDeviceMemory om;CK(vkAllocateMemory(dev,&ai,0,&om));CK(vkBindBufferMemory(dev,ob,om,0));uint32_t*op;CK(vkMapMemory(dev,om,0,VK_WHOLE_SIZE,0,(void**)&op));memset(op,0xAB,64);
  VkDescriptorSetLayout dsl[3];
  VkDescriptorSetLayoutBinding b0={0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,0};VkDescriptorSetLayoutCreateInfo l0={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=1,.pBindings=&b0};CK(vkCreateDescriptorSetLayout(dev,&l0,0,&dsl[0]));
  VkDescriptorBindingFlags fl=VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT|VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT|VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo bf={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,.bindingCount=1,.pBindingFlags=&fl};
  VkDescriptorSetLayoutBinding b1={0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,N,VK_SHADER_STAGE_COMPUTE_BIT,0};VkDescriptorSetLayoutCreateInfo l1={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.pNext=&bf,.flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,.bindingCount=1,.pBindings=&b1};CK(vkCreateDescriptorSetLayout(dev,&l1,0,&dsl[1]));
  VkDescriptorSetLayoutBinding b2={0,VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,N,VK_SHADER_STAGE_COMPUTE_BIT,0};VkDescriptorSetLayoutCreateInfo l2={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.pNext=&bf,.flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,.bindingCount=1,.pBindings=&b2};CK(vkCreateDescriptorSetLayout(dev,&l2,0,&dsl[2]));
  VkPushConstantRange pcr={VK_SHADER_STAGE_COMPUTE_BIT,0,8};VkPipelineLayoutCreateInfo pli={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=3,.pSetLayouts=dsl,.pushConstantRangeCount=1,.pPushConstantRanges=&pcr};VkPipelineLayout pl;CK(vkCreatePipelineLayout(dev,&pli,0,&pl));
  VkDescriptorPoolSize ps[2]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,N+1},{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,N}};VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.flags=VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,.maxSets=3,.poolSizeCount=2,.pPoolSizes=ps};VkDescriptorPool dp;CK(vkCreateDescriptorPool(dev,&dpi,0,&dp));
  uint32_t vcs[3]={0,N,N};VkDescriptorSetVariableDescriptorCountAllocateInfo vca={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,.descriptorSetCount=3,.pDescriptorCounts=vcs};
  VkDescriptorSetAllocateInfo dsa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.pNext=&vca,.descriptorPool=dp,.descriptorSetCount=3,.pSetLayouts=dsl};VkDescriptorSet ds[3];CK(vkAllocateDescriptorSets(dev,&dsa,ds));
  VkDescriptorBufferInfo dbi={ob,0,VK_WHOLE_SIZE};VkWriteDescriptorSet w={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds[0],.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&dbi};vkUpdateDescriptorSets(dev,1,&w,0,0);
  FILE*f=fopen("read.comp.spv","rb");fseek(f,0,2);long cs=ftell(f);rewind(f);void*code=malloc(cs);fread(code,1,cs,f);fclose(f);
  VkShaderModuleCreateInfo smi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=cs,.pCode=code};VkShaderModule sm;CK(vkCreateShaderModule(dev,&smi,0,&sm));
  VkComputePipelineCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=sm,.pName="main"},.layout=pl};VkPipeline pipe;CK(vkCreateComputePipelines(dev,0,1,&cpi,0,&pipe));
  VkCommandPoolCreateInfo cpo={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};VkCommandPool pool;CK(vkCreateCommandPool(dev,&cpo,0,&pool));VkCommandBufferAllocateInfo cba={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.commandBufferCount=1};VkCommandBuffer cb;CK(vkAllocateCommandBuffers(dev,&cba,&cb));
  VkCommandBufferBeginInfo bb={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(cb,&bb));vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipe);vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pl,0,3,ds,0,0);
  uint32_t pcv[2]={77777,WHICH};vkCmdPushConstants(cb,pl,VK_SHADER_STAGE_COMPUTE_BIT,0,8,pcv);vkCmdDispatch(cb,1,1,1);CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cb};VkResult rr=vkQueueSubmit(qu,1,&si,0);if(!rr)rr=vkQueueWaitIdle(qu);
  if(rr){printf("%s not written (index 77777) -> ERROR %d (DEVICE_LOST)\n",WHICH?"texture":"storage buffer",rr);return 1;}
  printf("%s not written (index 77777) -> read without fault, value=%u\n",WHICH?"texture":"storage buffer",op[WHICH]);return 0;}
