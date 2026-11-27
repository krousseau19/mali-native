#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_); exit(2);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mt(uint32_t b,VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++)if((b>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f)return i;return 0;}
static VkShaderModule ld(const char*p){FILE*f=fopen(p,"rb");fseek(f,0,2);long s=ftell(f);rewind(f);void*b=malloc(s);fread(b,1,s,f);fclose(f);
  VkShaderModuleCreateInfo ci={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=s,.pCode=b};VkShaderModule m;CK(vkCreateShaderModule(dev,&ci,0,&m));free(b);return m;}
static void img(VkFormat f,VkImageUsageFlags u,VkImageAspectFlags a,VkImage*i,VkImageView*v){
  VkImageCreateInfo ic={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,.format=f,.extent={64,64,1},.mipLevels=1,.arrayLayers=1,.samples=1,.usage=u};CK(vkCreateImage(dev,&ic,0,i));
  VkMemoryRequirements r;vkGetImageMemoryRequirements(dev,*i,&r);VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,0)};VkDeviceMemory m;CK(vkAllocateMemory(dev,&ai,0,&m));CK(vkBindImageMemory(dev,*i,m,0));
  VkImageViewCreateInfo vc={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=*i,.viewType=VK_IMAGE_VIEW_TYPE_2D,.format=f,.subresourceRange={a,0,1,0,1}};CK(vkCreateImageView(dev,&vc,0,v));}
int main(int argc,char**argv){
  const char*mode=argv[1]; /* A, B, C */
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  VkPhysicalDeviceFeatures pf;vkGetPhysicalDeviceFeatures(pd,&pf);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceVulkan13Features v13={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,.dynamicRendering=1};
  VkPhysicalDeviceFeatures2 f2={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,.pNext=&v13};f2.features.shaderClipDistance=pf.shaderClipDistance;
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.pNext=&f2,.queueCreateInfoCount=1,.pQueueCreateInfos=&q};CK(vkCreateDevice(pd,&dci,0,&dev));
  VkQueue qu;vkGetDeviceQueue(dev,0,0,&qu);
  int depthonly = mode[0]=='C';
  VkImage ci_,di;VkImageView cv,dv;img(VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT,&ci_,&cv);
  img(VK_FORMAT_D32_SFLOAT,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_DEPTH_BIT,&di,&dv);
  VkPipelineLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};VkPipelineLayout lay;CK(vkCreatePipelineLayout(dev,&lci,0,&lay));
  VkPipelineShaderStageCreateInfo st[2]={{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,.module=ld("vs.vert.spv"),.pName="main"},
    {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=ld(mode[0]=='B'?"fs_read.frag.spv":"fs_red.frag.spv"),.pName="main"}};
  VkPipelineVertexInputStateCreateInfo vi={.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia={.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport vp={0,0,64,64,0,1};VkRect2D sc={{0,0},{64,64}};VkPipelineViewportStateCreateInfo vps={.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,.viewportCount=1,.pViewports=&vp,.scissorCount=1,.pScissors=&sc};
  VkPipelineRasterizationStateCreateInfo rs={.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,.lineWidth=1};
  VkPipelineMultisampleStateCreateInfo ms={.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,.rasterizationSamples=1};
  VkPipelineDepthStencilStateCreateInfo ds={.sType=VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,.depthTestEnable=1,.depthWriteEnable=1,.depthCompareOp=VK_COMPARE_OP_ALWAYS};
  VkPipelineColorBlendAttachmentState ba={.colorWriteMask=0xf};VkPipelineColorBlendStateCreateInfo cb={.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,.attachmentCount=depthonly?0:1,.pAttachments=&ba};
  VkFormat cf=VK_FORMAT_R8G8B8A8_UNORM;VkPipelineRenderingCreateInfo ri={.sType=VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,.colorAttachmentCount=depthonly?0:1,.pColorAttachmentFormats=&cf,.depthAttachmentFormat=VK_FORMAT_D32_SFLOAT};
  VkGraphicsPipelineCreateInfo gp={.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,.pNext=&ri,.stageCount=depthonly?1:2,.pStages=st,.pVertexInputState=&vi,.pInputAssemblyState=&ia,.pViewportState=&vps,.pRasterizationState=&rs,.pMultisampleState=&ms,.pDepthStencilState=&ds,.pColorBlendState=&cb,.layout=lay};
  VkPipeline pipe;printf("[%s] vkCreateGraphicsPipelines...\n",mode);fflush(stdout);CK(vkCreateGraphicsPipelines(dev,0,1,&gp,0,&pipe));printf("[%s] pipeline OK\n",mode);
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=64*64*4,.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT};VkBuffer rb;CK(vkCreateBuffer(dev,&bi,0,&rb));
  VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,rb,&r);VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mt(r.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};VkDeviceMemory rm;CK(vkAllocateMemory(dev,&ai,0,&rm));CK(vkBindBufferMemory(dev,rb,rm,0));void*rp;CK(vkMapMemory(dev,rm,0,VK_WHOLE_SIZE,0,&rp));
  VkCommandPoolCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};VkCommandPool pool;CK(vkCreateCommandPool(dev,&cpi,0,&pool));
  VkCommandBufferAllocateInfo ca={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.commandBufferCount=1};VkCommandBuffer c;CK(vkAllocateCommandBuffers(dev,&ca,&c));
  VkCommandBufferBeginInfo bb={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(c,&bb));
  VkImageMemoryBarrier b0[2]={{.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,.newLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,.srcQueueFamilyIndex=~0u,.dstQueueFamilyIndex=~0u,.image=ci_,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}},
    {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.dstAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,.newLayout=VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,.srcQueueFamilyIndex=~0u,.dstQueueFamilyIndex=~0u,.image=di,.subresourceRange={VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1}}};
  vkCmdPipelineBarrier(c,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,0,0,0,0,0,2,b0);
  VkRenderingAttachmentInfo ca_={.sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,.imageView=cv,.imageLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,.storeOp=VK_ATTACHMENT_STORE_OP_STORE};
  VkRenderingAttachmentInfo da={.sType=VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,.imageView=dv,.imageLayout=VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,.storeOp=VK_ATTACHMENT_STORE_OP_STORE,.clearValue.depthStencil={1.0f,0}};
  VkRenderingInfo rinf={.sType=VK_STRUCTURE_TYPE_RENDERING_INFO,.renderArea={{0,0},{64,64}},.layerCount=1,.colorAttachmentCount=depthonly?0:1,.pColorAttachments=&ca_,.pDepthAttachment=&da};
  vkCmdBeginRendering(c,&rinf);vkCmdBindPipeline(c,VK_PIPELINE_BIND_POINT_GRAPHICS,pipe);vkCmdDraw(c,3,1,0,0);vkCmdEndRendering(c);
  VkImageMemoryBarrier b1={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.srcAccessMask=depthonly?VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT:VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT,
    .oldLayout=depthonly?VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,.srcQueueFamilyIndex=~0u,.dstQueueFamilyIndex=~0u,.image=depthonly?di:ci_,.subresourceRange={depthonly?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
  vkCmdPipelineBarrier(c,VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,0,0,0,1,&b1);
  VkBufferImageCopy cp={.imageSubresource={depthonly?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={64,64,1}};
  vkCmdCopyImageToBuffer(c,depthonly?di:ci_,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,rb,1,&cp);CK(vkEndCommandBuffer(c));
  VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&c};CK(vkQueueSubmit(qu,1,&si,0));CK(vkQueueWaitIdle(qu));
  int bad=0;
  for(int y=0;y<64;y++)for(int x=0;x<64;x++){
    float ndcx=(x+0.5f)/32.0f-1.0f;int inside=ndcx>=0;
    if(depthonly){float d=((float*)rp)[y*64+x];float exp=inside?0.5f:1.0f;if(d<exp-0.01f||d>exp+0.01f)bad++;}
    else{unsigned char*p=(unsigned char*)rp+(y*64+x)*4;
      int expR = !inside?0:(mode[0]=='A'?255:(int)(ndcx*255+0.5f));
      if(abs((int)p[0]-expR)>3||p[1]!=0)bad++;}
  }
  printf("[%s] %d/4096 pixels wrong -> %s\n",mode,bad,bad?"FAIL":"OK");return bad?1:0;}
