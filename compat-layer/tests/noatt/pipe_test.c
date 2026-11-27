#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
static VkShaderModule ld(const char*p){FILE*f=fopen(p,"rb");fseek(f,0,2);long s=ftell(f);rewind(f);void*b=malloc(s);fread(b,1,s,f);fclose(f);VkShaderModuleCreateInfo ci={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=s,.pCode=b};VkShaderModule m;CK(vkCreateShaderModule(dev,&ci,0,&m));return m;}
static long rss_file(void){FILE*f=fopen("/proc/self/status","r");char l[256];long v=0;while(fgets(l,256,f))if(!strncmp(l,"RssFile:",8))v=atol(l+8);fclose(f);return v/1024;}
int main(int argc,char**argv){
  uint32_t AW=atoi(argv[1]),AH=atoi(argv[2]),LAY=atoi(argv[3]); int VP=64;
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceVulkan13Features v13={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,.dynamicRendering=1};
  VkPhysicalDeviceFeatures2 f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&v13};f2.features.fragmentStoresAndAtomics=1;
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&f2,.queueCreateInfoCount=1,.pQueueCreateInfos=&q};CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=256,.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};VkBuffer sb;CK(vkCreateBuffer(dev,&bi,0,&sb));
  VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,sb,&r);VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};VkDeviceMemory sm;CK(vkAllocateMemory(dev,&ai,0,&sm));CK(vkBindBufferMemory(dev,sb,sm,0));uint32_t*sp;CK(vkMapMemory(dev,sm,0,VK_WHOLE_SIZE,0,(void**)&sp));
  VkDescriptorSetLayoutBinding bd={0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_FRAGMENT_BIT,0};VkDescriptorSetLayoutCreateInfo dl={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=1,.pBindings=&bd};VkDescriptorSetLayout dsl;CK(vkCreateDescriptorSetLayout(dev,&dl,0,&dsl));
  VkPipelineLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&dsl};VkPipelineLayout lay;CK(vkCreatePipelineLayout(dev,&lci,0,&lay));
  VkDescriptorPoolSize ps={VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1};VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=1,.pPoolSizes=&ps};VkDescriptorPool dp;CK(vkCreateDescriptorPool(dev,&dpi,0,&dp));
  VkDescriptorSetAllocateInfo dsa={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=dp,.descriptorSetCount=1,.pSetLayouts=&dsl};VkDescriptorSet ds;CK(vkAllocateDescriptorSets(dev,&dsa,&ds));
  VkDescriptorBufferInfo dbi={sb,0,VK_WHOLE_SIZE};VkWriteDescriptorSet w={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=ds,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&dbi};vkUpdateDescriptorSets(dev,1,&w,0,0);
  VkPipelineShaderStageCreateInfo st[2]={{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,.module=ld("tri.vert.spv"),.pName="main"},{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=ld("uav.frag.spv"),.pName="main"}};
  VkPipelineVertexInputStateCreateInfo vi={.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};VkPipelineInputAssemblyStateCreateInfo ia={.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport vp={0,0,VP,VP,0,1};VkRect2D sc={{0,0},{VP,VP}};VkPipelineViewportStateCreateInfo vps={.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,.viewportCount=1,.pViewports=&vp,.scissorCount=1,.pScissors=&sc};
  VkPipelineRasterizationStateCreateInfo rs={.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,.lineWidth=1};VkPipelineMultisampleStateCreateInfo ms={.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,.rasterizationSamples=1};
  VkPipelineColorBlendStateCreateInfo cb={.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};VkPipelineRenderingCreateInfo ri={.sType=VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  VkGraphicsPipelineCreateInfo gp={.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,.pNext=&ri,.stageCount=2,.pStages=st,.pVertexInputState=&vi,.pInputAssemblyState=&ia,.pViewportState=&vps,.pRasterizationState=&rs,.pMultisampleState=&ms,.pColorBlendState=&cb,.layout=lay};
  int NP=atoi(argv[4]); long before=rss_file();
  /* distinct pipelines: vary a specialization constant-free state (depth bias / cull) and viewport */
  VkPipeline *pl_=malloc(sizeof(VkPipeline)*NP);
  for(int i=0;i<NP;i++){ rs.depthBiasConstantFactor=(float)i; rs.depthBiasEnable=1; vp.width=(float)(64+(i%64)); CK(vkCreateGraphicsPipelines(dev,0,1,&gp,0,&pl_[i])); }
  printf("%d pipelines (same shaders) -> RssFile +%ld MiB, RssAnon ", NP, rss_file()-before);
  { FILE*f=fopen("/proc/self/status","r");char l[256];while(fgets(l,256,f))if(!strncmp(l,"RssAnon:",8))printf("%ld MiB\n",atol(l+8)/1024);fclose(f);}
  return 0;}
